#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "tree.h"
#include "config.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef struct {
    const uint8_t *oid_bytes;
    uint8_t oid_len;
    uint16_t donor_wt_idx;
    const cleft_index_entry *entry;
} oid_map_slot;

typedef struct {
    oid_map_slot *slots;
    size_t mask;
    size_t count;
} oid_map;

static uint64_t oid_hash64(const uint8_t *bytes, uint8_t len) {
    uint64_t h = 14695981039346656037ULL;
    size_t n = len < 8 ? len : 8;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)bytes[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static int oid_map_init(oid_map *m, size_t expected) {
    size_t cap = 1024;
    while (cap < expected * 2) {
        cap *= 2;
    }
    m->slots = calloc(cap, sizeof(oid_map_slot));
    if (m->slots == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    m->mask = cap - 1;
    m->count = 0;
    return CLEFT_OK;
}

static void oid_map_free(oid_map *m) {
    free(m->slots);
    m->slots = NULL;
    m->mask = 0;
    m->count = 0;
}

static void oid_map_insert(oid_map *m, uint16_t donor_idx, const cleft_index_entry *e) {
    size_t idx = (size_t)oid_hash64(e->oid.bytes, e->oid.len) & m->mask;
    for (;;) {
        oid_map_slot *s = &m->slots[idx];
        if (s->entry == NULL) {
            s->oid_bytes = e->oid.bytes;
            s->oid_len = e->oid.len;
            s->donor_wt_idx = donor_idx;
            s->entry = e;
            m->count++;
            return;
        }
        if (s->oid_len == e->oid.len && memcmp(s->oid_bytes, e->oid.bytes, e->oid.len) == 0) {
            return;
        }
        idx = (idx + 1) & m->mask;
    }
}

static const oid_map_slot *oid_map_find(const oid_map *m, const cleft_oid *oid) {
    if (m->slots == NULL) {
        return NULL;
    }
    size_t idx = (size_t)oid_hash64(oid->bytes, oid->len) & m->mask;
    for (;;) {
        const oid_map_slot *s = &m->slots[idx];
        if (s->entry == NULL) {
            return NULL;
        }
        if (s->oid_len == oid->len && memcmp(s->oid_bytes, oid->bytes, oid->len) == 0) {
            return s;
        }
        idx = (idx + 1) & m->mask;
    }
}

int cleft_plan_sort_cmp_paths(const char *a, size_t alen, const char *b, size_t blen) {
    size_t minl = alen < blen ? alen : blen;
    int c = memcmp(a, b, minl);
    if (c != 0) {
        return c;
    }
    if (alen == blen) {
        return 0;
    }
    return alen < blen ? -1 : 1;
}

static uint32_t find_dir_len(const char *path, size_t len) {
    for (size_t i = len; i > 0; i--) {
        if (path[i - 1] == '/') {
            return (uint32_t)(i - 1);
        }
    }
    return 0;
}

static bool path_is_gitattributes(const char *path, size_t len) {
    if (len == 14 && memcmp(path, ".gitattributes", 14) == 0) {
        return true;
    }
    if (len > 15 && memcmp(path + len - 15, "/.gitattributes", 15) == 0) {
        return true;
    }
    return false;
}

static int plan_push(cleft_plan *plan, const char *path, size_t path_len, uint32_t mode, const cleft_oid *oid) {
    if (!cleft_path_is_safe(path, path_len)) {
        return CLEFT_ERR_FORMAT;
    }
    if (plan->count == plan->cap) {
        size_t ncap = plan->cap == 0 ? 1024 : plan->cap * 2;
        cleft_target_entry *ne = realloc(plan->entries, ncap * sizeof(cleft_target_entry));
        if (ne == NULL) {
            return CLEFT_ERR_NOMEM;
        }
        plan->entries = ne;
        plan->cap = ncap;
    }
    char *copy = cleft_arena_strndup(&plan->arena, path, path_len);
    if (copy == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    cleft_target_entry *te = &plan->entries[plan->count++];
    memset(te, 0, sizeof(*te));
    te->path = copy;
    te->path_len = (uint32_t)path_len;
    te->dir_len = find_dir_len(copy, path_len);
    te->mode = mode;
    te->oid = *oid;
    if (mode == 0160000u) {
        plan->has_submodules = true;
    }
    if (path_is_gitattributes(copy, path_len)) {
        plan->has_gitattributes = true;
    }
    return CLEFT_OK;
}

typedef struct {
    uint32_t mode;
    const char *name;
    size_t name_len;
    cleft_oid oid;
} raw_tree_item;

static int parse_tree_items(const uint8_t *buf, size_t len, cleft_hash_alg alg, raw_tree_item **items_out, size_t *count_out) {
    size_t rawsz = cleft_oid_rawsz(alg);
    size_t cap = 64;
    size_t cnt = 0;
    raw_tree_item *items = malloc(cap * sizeof(raw_tree_item));
    if (items == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    size_t pos = 0;
    while (pos < len) {
        uint32_t mode = 0;
        size_t mstart = pos;
        while (pos < len && buf[pos] != ' ') {
            if (buf[pos] < '0' || buf[pos] > '7') {
                free(items);
                return CLEFT_ERR_FORMAT;
            }
            mode = (mode << 3) | (uint32_t)(buf[pos] - '0');
            pos++;
        }
        if (pos == mstart || pos >= len || buf[pos] != ' ') {
            free(items);
            return CLEFT_ERR_FORMAT;
        }
        pos++;
        const uint8_t *nul = memchr(buf + pos, '\0', len - pos);
        if (nul == NULL) {
            free(items);
            return CLEFT_ERR_FORMAT;
        }
        const char *name = (const char *)(buf + pos);
        size_t nlen = (size_t)(nul - (buf + pos));
        pos = (size_t)(nul - buf) + 1;
        if (pos + rawsz > len || nlen == 0) {
            free(items);
            return CLEFT_ERR_FORMAT;
        }
        if (cnt == cap) {
            cap *= 2;
            raw_tree_item *ni = realloc(items, cap * sizeof(raw_tree_item));
            if (ni == NULL) {
                free(items);
                return CLEFT_ERR_NOMEM;
            }
            items = ni;
        }
        items[cnt].mode = mode;
        items[cnt].name = name;
        items[cnt].name_len = nlen;
        memset(&items[cnt].oid, 0, sizeof(items[cnt].oid));
        items[cnt].oid.len = (uint8_t)rawsz;
        memcpy(items[cnt].oid.bytes, buf + pos, rawsz);
        cnt++;
        pos += rawsz;
    }
    *items_out = items;
    *count_out = cnt;
    return CLEFT_OK;
}

static int raw_tree_item_cmp(const raw_tree_item *a, const raw_tree_item *b) {
    size_t minl = a->name_len < b->name_len ? a->name_len : b->name_len;
    int c = memcmp(a->name, b->name, minl);
    if (c != 0) {
        return c;
    }
    int ca = a->name_len > minl ? (unsigned char)a->name[minl] : (a->mode == 040000u ? '/' : 0);
    int cb = b->name_len > minl ? (unsigned char)b->name[minl] : (b->mode == 040000u ? '/' : 0);
    return ca - cb;
}

static size_t index_lower_bound(const cleft_index *idx, const char *prefix, size_t plen) {
    size_t lo = 0;
    size_t hi = idx->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const cleft_index_entry *e = &idx->entries[mid];
        int cmp = cleft_plan_sort_cmp_paths(e->path, e->path_len, prefix, plen);
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static int copy_subtree_from_index(cleft_plan *plan, const cleft_index *src_idx, const char *prefix, size_t plen) {
    char bound[CLEFT_PATH_MAX];
    if (plen + 2 > sizeof(bound)) {
        return CLEFT_ERR_FORMAT;
    }
    memcpy(bound, prefix, plen);
    bound[plen] = '/';
    size_t blen = plen + 1;
    size_t start = index_lower_bound(src_idx, bound, blen);
    for (size_t i = start; i < src_idx->count; i++) {
        const cleft_index_entry *e = &src_idx->entries[i];
        if (e->path_len <= blen || memcmp(e->path, bound, blen) != 0) {
            break;
        }
        int rc = plan_push(plan, e->path, e->path_len, e->mode, &e->oid);
        if (rc != CLEFT_OK) {
            return rc;
        }
    }
    return CLEFT_OK;
}

static int walk_tree_diff(
    cleft_odb *odb,
    const cleft_index *src_idx,
    bool src_idx_matches_src_tree,
    const cleft_oid *src_tree_oid,
    const cleft_oid *dst_tree_oid,
    const char *prefix,
    size_t prefix_len,
    cleft_plan *plan
) {
    if (src_idx_matches_src_tree && src_tree_oid != NULL && cleft_oid_eq(src_tree_oid, dst_tree_oid)) {
        if (prefix_len == 0) {
            for (size_t i = 0; i < src_idx->count; i++) {
                const cleft_index_entry *e = &src_idx->entries[i];
                int rc = plan_push(plan, e->path, e->path_len, e->mode, &e->oid);
                if (rc != CLEFT_OK) {
                    return rc;
                }
            }
            return CLEFT_OK;
        }
        return copy_subtree_from_index(plan, src_idx, prefix, prefix_len);
    }

    cleft_obj_type dtype = CLEFT_OBJ_NONE;
    uint8_t *dbuf = NULL;
    size_t dlen = 0;
    int rc = cleft_odb_read(odb, dst_tree_oid, &dtype, &dbuf, &dlen);
    if (rc != CLEFT_OK || dtype != CLEFT_OBJ_TREE) {
        free(dbuf);
        return rc != CLEFT_OK ? rc : CLEFT_ERR_FORMAT;
    }
    raw_tree_item *ditems = NULL;
    size_t dcnt = 0;
    rc = parse_tree_items(dbuf, dlen, odb->hash_alg, &ditems, &dcnt);
    if (rc != CLEFT_OK) {
        free(dbuf);
        return rc;
    }

    uint8_t *sbuf = NULL;
    size_t slen = 0;
    raw_tree_item *sitems = NULL;
    size_t scnt = 0;
    if (src_idx_matches_src_tree && src_tree_oid != NULL) {
        cleft_obj_type stype = CLEFT_OBJ_NONE;
        if (cleft_odb_read(odb, src_tree_oid, &stype, &sbuf, &slen) == CLEFT_OK && stype == CLEFT_OBJ_TREE) {
            if (parse_tree_items(sbuf, slen, odb->hash_alg, &sitems, &scnt) != CLEFT_OK) {
                sitems = NULL;
                scnt = 0;
            }
        }
    }

    size_t si = 0;
    char child_path[CLEFT_PATH_MAX];
    for (size_t di = 0; di < dcnt; di++) {
        const raw_tree_item *d = &ditems[di];
        while (si < scnt && raw_tree_item_cmp(&sitems[si], d) < 0) {
            si++;
        }
        const cleft_oid *matched_src_sub = NULL;
        if (si < scnt && raw_tree_item_cmp(&sitems[si], d) == 0 && sitems[si].mode == 040000u) {
            matched_src_sub = &sitems[si].oid;
        }
        size_t cplen;
        if (prefix_len == 0) {
            if (d->name_len >= sizeof(child_path)) {
                rc = CLEFT_ERR_FORMAT;
                break;
            }
            memcpy(child_path, d->name, d->name_len);
            cplen = d->name_len;
        } else {
            if (prefix_len + 1 + d->name_len >= sizeof(child_path)) {
                rc = CLEFT_ERR_FORMAT;
                break;
            }
            memcpy(child_path, prefix, prefix_len);
            child_path[prefix_len] = '/';
            memcpy(child_path + prefix_len + 1, d->name, d->name_len);
            cplen = prefix_len + 1 + d->name_len;
        }
        child_path[cplen] = '\0';

        if (d->mode == 040000u) {
            rc = walk_tree_diff(odb, src_idx, src_idx_matches_src_tree, matched_src_sub, &d->oid, child_path, cplen, plan);
            if (rc != CLEFT_OK) {
                break;
            }
        } else {
            uint32_t norm_mode = d->mode;
            if (norm_mode == 0100664u) {
                norm_mode = 0100644u;
            }
            rc = plan_push(plan, child_path, cplen, norm_mode, &d->oid);
            if (rc != CLEFT_OK) {
                break;
            }
        }
    }

    free(sitems);
    free(sbuf);
    free(ditems);
    free(dbuf);
    return rc;
}

static int target_entry_cmp(const void *va, const void *vb) {
    const cleft_target_entry *a = (const cleft_target_entry *)va;
    const cleft_target_entry *b = (const cleft_target_entry *)vb;
    return cleft_plan_sort_cmp_paths(a->path, a->path_len, b->path, b->path_len);
}

static const cleft_index_entry *match_sorted_path(
    const cleft_index *idx, size_t *cursor, const char *path, size_t len
) {
    while (*cursor < idx->count) {
        const cleft_index_entry *e = &idx->entries[*cursor];
        int cmp = cleft_plan_sort_cmp_paths(e->path, e->path_len, path, len);
        if (cmp >= 0) {
            return cmp == 0 ? e : NULL;
        }
        (*cursor)++;
    }
    return NULL;
}

typedef struct {
    char *pat;
    size_t pat_len;
    bool negated;
    bool dir_only;
    bool leading_slash;
    bool anchored;
    bool has_meta;
} sparse_rule;

static bool pattern_has_meta(const char *p, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (p[i] == '*' || p[i] == '?' || p[i] == '[' || p[i] == '\\') {
            return true;
        }
    }
    return false;
}

static const char *fold_path_ascii(const char *path, bool ignore_case, char *buf, size_t buf_sz) {
    if (!ignore_case) {
        return path;
    }
    size_t len = strlen(path);
    if (len >= buf_sz) {
        len = buf_sz - 1;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)path[i];
        if (c >= 'A' && c <= 'Z') {
            c = (unsigned char)(c - 'A' + 'a');
        }
        buf[i] = (char)c;
    }
    buf[len] = '\0';
    return buf;
}

typedef enum {
    CONE_RULE_NONE = 0,
    CONE_RULE_RECURSIVE = 1,
    CONE_RULE_PARENT = 2
} cone_rule_kind;

typedef struct {
    bool full_cone;
    cone_rule_kind *kinds;
    char **dirs;
    size_t *dir_lens;
    size_t nrules;
} cone_ruleset;

static void free_cone_ruleset(cone_ruleset *cs) {
    if (cs->dirs != NULL) {
        for (size_t i = 0; i < cs->nrules; i++) {
            free(cs->dirs[i]);
        }
    }
    free(cs->dirs);
    free(cs->dir_lens);
    free(cs->kinds);
    memset(cs, 0, sizeof(*cs));
}

static bool cone_unescape_dir(const char *p, size_t len, char *out, size_t out_sz, size_t *out_len) {
    if (len == 0 || out_sz == 0) {
        return false;
    }
    size_t w = 0;
    for (size_t i = 0; i < len; i++) {
        char c = p[i];
        if (c == '\\') {
            if (i + 1 >= len) {
                return false;
            }
            char next = p[i + 1];
            if (next != '\\' && next != '*' && next != '?' && next != '[') {
                return false;
            }
            if (w + 1 >= out_sz) {
                return false;
            }
            out[w++] = next;
            i++;
            continue;
        }
        if (c == '*' || c == '?' || c == '[') {
            return false;
        }
        if (w + 1 >= out_sz) {
            return false;
        }
        out[w++] = c;
    }
    out[w] = '\0';
    *out_len = w;
    return true;
}

static bool build_cone_ruleset(const sparse_rule *rules, size_t nrules, bool has_empty_slash, cone_ruleset *cs) {
    memset(cs, 0, sizeof(*cs));
    if (has_empty_slash) {
        return false;
    }
    if (nrules == 0) {
        return true;
    }
    cs->nrules = nrules;
    cs->kinds = calloc(nrules, sizeof(*cs->kinds));
    cs->dirs = calloc(nrules, sizeof(*cs->dirs));
    cs->dir_lens = calloc(nrules, sizeof(*cs->dir_lens));
    if (cs->kinds == NULL || cs->dirs == NULL || cs->dir_lens == NULL) {
        free_cone_ruleset(cs);
        return false;
    }
    char unesc[CLEFT_PATH_MAX];
    for (size_t i = 0; i < nrules; i++) {
        const sparse_rule *r = &rules[i];
        if (!r->leading_slash) {
            free_cone_ruleset(cs);
            return false;
        }
        if (r->pat_len == 1 && r->pat[0] == '*') {
            if (!r->negated && !r->dir_only) {
                cs->full_cone = true;
                continue;
            }
            if (r->negated && r->dir_only) {
                cs->full_cone = false;
                continue;
            }
            if (!r->negated && r->dir_only) {
                continue;
            }
            free_cone_ruleset(cs);
            return false;
        }
        if (!r->dir_only) {
            free_cone_ruleset(cs);
            return false;
        }
        size_t ulen = 0;
        if (!r->negated) {
            if (!cone_unescape_dir(r->pat, r->pat_len, unesc, sizeof(unesc), &ulen)) {
                free_cone_ruleset(cs);
                return false;
            }
            for (size_t j = 0; j < i; j++) {
                if (cs->kinds[j] == CONE_RULE_PARENT &&
                    cs->dir_lens[j] == ulen &&
                    memcmp(cs->dirs[j], unesc, ulen) == 0) {
                    free_cone_ruleset(cs);
                    return false;
                }
            }
            char *copy = malloc(ulen + 1);
            if (copy == NULL) {
                free_cone_ruleset(cs);
                return false;
            }
            memcpy(copy, unesc, ulen + 1);
            cs->dirs[i] = copy;
            cs->dir_lens[i] = ulen;
            cs->kinds[i] = CONE_RULE_RECURSIVE;
            continue;
        }
        if (r->pat_len < 3 || r->pat[r->pat_len - 1] != '*' || r->pat[r->pat_len - 2] != '/') {
            free_cone_ruleset(cs);
            return false;
        }
        if (!cone_unescape_dir(r->pat, r->pat_len - 2, unesc, sizeof(unesc), &ulen)) {
            free_cone_ruleset(cs);
            return false;
        }
        bool matched_recursive = false;
        for (size_t j = i; j > 0; j--) {
            size_t idx = j - 1;
            if (cs->kinds[idx] == CONE_RULE_RECURSIVE &&
                cs->dir_lens[idx] == ulen &&
                memcmp(cs->dirs[idx], unesc, ulen) == 0) {
                cs->kinds[idx] = CONE_RULE_PARENT;
                matched_recursive = true;
                break;
            }
        }
        if (!matched_recursive) {
            free_cone_ruleset(cs);
            return false;
        }
    }
    return true;
}

static int sparse_last_match_exact(const char *path, bool is_dir, const sparse_rule *rules, size_t nrules) {
    for (size_t i = nrules; i > 0; i--) {
        const sparse_rule *r = &rules[i - 1];
        if (cleft_gitignore_match_path(r->pat, path, r->anchored, is_dir, r->dir_only)) {
            return r->negated ? -1 : 1;
        }
    }
    return 0;
}

static bool sparse_match_cone(const char *path, const cone_ruleset *cs, bool ignore_case) {
    if (cs->full_cone) {
        return true;
    }
    char folded[CLEFT_PATH_MAX];
    const char *p = fold_path_ascii(path, ignore_case, folded, sizeof(folded));
    const char *last_slash = strrchr(p, '/');
    if (last_slash == NULL) {
        return true;
    }
    size_t parent_len = (size_t)(last_slash - p);
    for (size_t i = 0; i < cs->nrules; i++) {
        cone_rule_kind kind = cs->kinds[i];
        if (kind == CONE_RULE_NONE) {
            continue;
        }
        size_t dlen = cs->dir_lens[i];
        if (kind == CONE_RULE_PARENT) {
            if (dlen == parent_len && memcmp(p, cs->dirs[i], dlen) == 0) {
                return true;
            }
        } else if (kind == CONE_RULE_RECURSIVE) {
            if (dlen <= parent_len &&
                memcmp(p, cs->dirs[i], dlen) == 0 &&
                p[dlen] == '/') {
                return true;
            }
        }
    }
    return false;
}

static bool sparse_match_noncone(const char *path, const sparse_rule *rules, size_t nrules, bool ignore_case) {
    if (nrules == 0) {
        return false;
    }
    char folded[CLEFT_PATH_MAX];
    const char *p = fold_path_ascii(path, ignore_case, folded, sizeof(folded));
    int decision = sparse_last_match_exact(p, false, rules, nrules);
    if (decision != 0) {
        return decision > 0;
    }
    size_t plen = strlen(p);
    char dir_buf[CLEFT_PATH_MAX];
    if (plen >= sizeof(dir_buf)) {
        return false;
    }
    memcpy(dir_buf, p, plen + 1);
    for (size_t pos = plen; pos > 0; pos--) {
        if (dir_buf[pos - 1] == '/') {
            dir_buf[pos - 1] = '\0';
            decision = sparse_last_match_exact(dir_buf, true, rules, nrules);
            if (decision != 0) {
                return decision > 0;
            }
        }
    }
    return false;
}

static bool pattern_has_posix_bracket(const char *p, size_t len) {
    bool in_bracket = false;
    for (size_t i = 0; i < len; i++) {
        if (p[i] == '\\' && i + 1 < len) {
            i++;
            continue;
        }
        if (!in_bracket) {
            if (p[i] == '[') {
                in_bracket = true;
                if (i + 1 < len && (p[i + 1] == '!' || p[i + 1] == '^')) {
                    i++;
                }
                if (i + 1 < len && p[i + 1] == ']') {
                    i++;
                }
            }
            continue;
        }
        if (p[i] == '[' && i + 1 < len && (p[i + 1] == ':' || p[i + 1] == '=' || p[i + 1] == '.')) {
            return true;
        }
        if (p[i] == ']') {
            in_bracket = false;
        }
    }
    return false;
}

static size_t parse_sparse_rules(const uint8_t *raw, size_t len, bool ignore_case, sparse_rule **rules_out, bool *has_empty_slash_out) {
    if (has_empty_slash_out != NULL) {
        *has_empty_slash_out = false;
    }
    sparse_rule *rules = NULL;
    size_t nrules = 0;
    size_t cap = 0;
    size_t i = 0;
    if (len >= 3 && raw[0] == 0xEFu && raw[1] == 0xBBu && raw[2] == 0xBFu) {
        i = 3;
    }
    while (i < len) {
        size_t start = i;
        while (i < len && raw[i] != '\n') {
            i++;
        }
        size_t l = i - start;
        if (i < len) {
            i++;
        }
        while (l > 0 && raw[start + l - 1] == '\r') {
            l--;
        }
        while (l > 0 && raw[start + l - 1] == ' ') {
            size_t bs = 0;
            while (bs + 1 < l && raw[start + l - 2 - bs] == '\\') {
                bs++;
            }
            if ((bs & 1u) != 0u) {
                break;
            }
            l--;
        }
        if (l == 0 || raw[start] == '#') {
            continue;
        }
        bool neg = false;
        if (raw[start] == '!') {
            neg = true;
            start++;
            l--;
        }
        if (l == 0) {
            continue;
        }
        bool dir_only = raw[start + l - 1] == '/';
        if (dir_only) {
            l--;
        }
        bool leading_slash = l > 0 && raw[start] == '/';
        bool anchored = leading_slash;
        if (leading_slash) {
            start++;
            l--;
        }
        if (l == 0) {
            if (has_empty_slash_out != NULL) {
                *has_empty_slash_out = true;
            }
            continue;
        }
        if (!anchored && memchr(raw + start, '/', l) != NULL) {
            anchored = true;
        }
        if (nrules == cap) {
            cap = cap == 0 ? 32 : cap * 2;
            sparse_rule *nr = realloc(rules, cap * sizeof(sparse_rule));
            if (nr == NULL) {
                break;
            }
            rules = nr;
        }
        char *pat = malloc(l + 1);
        if (pat == NULL) {
            break;
        }
        memcpy(pat, raw + start, l);
        if (ignore_case) {
            for (size_t k = 0; k < l; k++) {
                unsigned char c = (unsigned char)pat[k];
                if (c >= 'A' && c <= 'Z') {
                    pat[k] = (char)(c - 'A' + 'a');
                }
            }
        }
        pat[l] = '\0';
        rules[nrules].pat = pat;
        rules[nrules].pat_len = l;
        rules[nrules].negated = neg;
        rules[nrules].leading_slash = leading_slash;
        rules[nrules].anchored = anchored;
        rules[nrules].dir_only = dir_only;
        rules[nrules].has_meta = pattern_has_meta(pat, l);
        nrules++;
    }
    *rules_out = rules;
    return nrules;
}

static void free_sparse_rules(sparse_rule *rules, size_t nrules) {
    for (size_t r = 0; r < nrules; r++) {
        free(rules[r].pat);
    }
    free(rules);
}

bool cleft_sparse_match_rules(const char *rules_text, size_t rules_len, bool cone, bool ignore_case, const char *path) {
    sparse_rule *rules = NULL;
    bool has_empty_slash = false;
    size_t nrules = parse_sparse_rules((const uint8_t *)rules_text, rules_len, ignore_case, &rules, &has_empty_slash);
    cone_ruleset cs;
    memset(&cs, 0, sizeof(cs));
    bool use_cone = cone && build_cone_ruleset(rules, nrules, has_empty_slash, &cs);
    bool keep = use_cone
        ? sparse_match_cone(path, &cs, ignore_case)
        : sparse_match_noncone(path, rules, nrules, ignore_case);
    free_cone_ruleset(&cs);
    free_sparse_rules(rules, nrules);
    return keep;
}

static int apply_sparse_checkout(const cleft_config *cfg, const char *src_git_dir, const char *common_dir, cleft_plan *plan) {
    if (!cfg->sparse_checkout) {
        return CLEFT_OK;
    }
    char spath[CLEFT_PATH_MAX];
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_path_join(spath, sizeof(spath), src_git_dir, "info/sparse-checkout") != CLEFT_OK ||
        cleft_read_entire_file(spath, &raw, &len) != CLEFT_OK) {
        if (cleft_path_join(spath, sizeof(spath), common_dir, "info/sparse-checkout") != CLEFT_OK ||
            cleft_read_entire_file(spath, &raw, &len) != CLEFT_OK) {
            return CLEFT_OK;
        }
    }
    sparse_rule *rules = NULL;
    bool has_empty_slash = false;
    size_t nrules = parse_sparse_rules(raw, len, cfg->ignore_case, &rules, &has_empty_slash);
    free(raw);
    cone_ruleset cs;
    memset(&cs, 0, sizeof(cs));
    bool use_cone = cfg->sparse_checkout_cone && build_cone_ruleset(rules, nrules, has_empty_slash, &cs);
    if (!use_cone) {
        for (size_t r = 0; r < nrules; r++) {
            if (pattern_has_posix_bracket(rules[r].pat, rules[r].pat_len)) {
                free_sparse_rules(rules, nrules);
                return CLEFT_ERR_FALLBACK;
            }
        }
    }
    for (size_t k = 0; k < plan->count; k++) {
        cleft_target_entry *te = &plan->entries[k];
        bool keep = use_cone
            ? sparse_match_cone(te->path, &cs, cfg->ignore_case)
            : sparse_match_noncone(te->path, rules, nrules, cfg->ignore_case);
        if (!keep) {
            te->action = CLEFT_ACT_SKIP_SPARSE;
        }
    }
    free_cone_ruleset(&cs);
    free_sparse_rules(rules, nrules);
    return CLEFT_OK;
}

static uint64_t fold_path_hash(const char *path, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)path[i];
        if (c >= 'A' && c <= 'Z') {
            c = (unsigned char)(c - 'A' + 'a');
        }
        h ^= (uint64_t)c;
        h *= 1099511628211ULL;
    }
    return h;
}

static bool paths_eq_ci(const char *a, size_t alen, const char *b, size_t blen) {
    if (alen != blen) {
        return false;
    }
    for (size_t i = 0; i < alen; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') {
            ca = (unsigned char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (unsigned char)(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

static bool path_has_non_ascii(const char *p, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (((unsigned char)p[i]) >= 0x80u) {
            return true;
        }
    }
    return false;
}

static void detect_case_collisions(cleft_plan *plan) {
    if (plan->count < 2) {
        return;
    }
    size_t cap = 1024;
    while (cap < plan->count * 2) {
        cap *= 2;
    }
    size_t *table = malloc(cap * sizeof(size_t));
    if (table == NULL) {
        return;
    }
    for (size_t i = 0; i < cap; i++) {
        table[i] = SIZE_MAX;
    }
    size_t mask = cap - 1;
    for (size_t i = 0; i < plan->count; i++) {
        cleft_target_entry *te = &plan->entries[i];
        if (te->action == CLEFT_ACT_SKIP_SPARSE) {
            continue;
        }
        if (path_has_non_ascii(te->path, te->path_len)) {
            te->case_collision = true;
            plan->has_case_collisions = true;
        }
        size_t slot = (size_t)fold_path_hash(te->path, te->path_len) & mask;
        for (;;) {
            if (table[slot] == SIZE_MAX) {
                table[slot] = i;
                break;
            }
            size_t prev_idx = table[slot];
            cleft_target_entry *pe = &plan->entries[prev_idx];
            if (paths_eq_ci(pe->path, pe->path_len, te->path, te->path_len)) {
                pe->case_collision = true;
                te->case_collision = true;
                plan->has_case_collisions = true;
                break;
            }
            slot = (slot + 1) & mask;
        }
    }
    free(table);
}

static unsigned attr_token_rules(const char *tok, size_t len, bool crlf_checkout) {
    if (len == 0 || tok[0] == '-' || tok[0] == '!') {
        return 0u;
    }
    if (len >= 7 && memcmp(tok, "filter=", 7) == 0) {
        return CLEFT_ATTR_RULE_CHECKOUT;
    }
    if (len >= 21 && memcmp(tok, "working-tree-encoding", 21) == 0) {
        return CLEFT_ATTR_RULE_CHECKOUT;
    }
    if (len == 5 && memcmp(tok, "ident", 5) == 0) {
        return CLEFT_ATTR_RULE_CHECKOUT;
    }
    if (len == 6 && memcmp(tok, "eol=lf", 6) == 0) {
        return CLEFT_ATTR_RULE_TEXT_CLEAN;
    }
    if (len >= 4 && memcmp(tok, "eol=", 4) == 0) {
        return CLEFT_ATTR_RULE_CHECKOUT;
    }
    if ((len == 4 && memcmp(tok, "text", 4) == 0) || (len > 5 && memcmp(tok, "text=", 5) == 0)) {
        return crlf_checkout ? CLEFT_ATTR_RULE_CHECKOUT : CLEFT_ATTR_RULE_TEXT_CLEAN;
    }
    if ((len == 4 && memcmp(tok, "crlf", 4) == 0) || (len > 5 && memcmp(tok, "crlf=", 5) == 0)) {
        return crlf_checkout ? CLEFT_ATTR_RULE_CHECKOUT : CLEFT_ATTR_RULE_TEXT_CLEAN;
    }
    return 0u;
}

unsigned cleft_attr_blob_rules(const uint8_t *data, size_t len, bool crlf_checkout) {
    unsigned mask = 0u;
    size_t i = 0;
    while (i < len) {
        size_t start = i;
        while (i < len && data[i] != '\n') {
            i++;
        }
        size_t l = i - start;
        if (i < len) {
            i++;
        }
        while (l > 0 && data[start + l - 1] == '\r') {
            l--;
        }
        while (l > 0 && (data[start] == ' ' || data[start] == '\t')) {
            start++;
            l--;
        }
        if (l == 0 || data[start] == '#') {
            continue;
        }
        if (l >= 6 && memcmp(data + start, "[attr]", 6) == 0) {
            return mask | CLEFT_ATTR_RULE_CHECKOUT;
        }
        size_t pos = 0;
        while (pos < l && data[start + pos] != ' ' && data[start + pos] != '\t') {
            if (data[start + pos] == '\\' && pos + 1 < l) {
                pos += 2;
            } else {
                pos++;
            }
        }
        while (pos < l) {
            while (pos < l && (data[start + pos] == ' ' || data[start + pos] == '\t')) {
                pos++;
            }
            size_t tstart = pos;
            while (pos < l && data[start + pos] != ' ' && data[start + pos] != '\t') {
                pos++;
            }
            if (pos > tstart) {
                mask |= attr_token_rules((const char *)(data + start + tstart), pos - tstart, crlf_checkout);
                if ((mask & CLEFT_ATTR_RULE_CHECKOUT) != 0u) {
                    return mask;
                }
            }
        }
    }
    return mask;
}

static bool resolve_attr_file_path(const char *raw_path, const char *base_dir, char *out, size_t out_sz) {
    if (raw_path == NULL || raw_path[0] == '\0') {
        return false;
    }
    if (raw_path[0] == '~' && (raw_path[1] == '/' || raw_path[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home == NULL || home[0] == '\0') {
            return false;
        }
        if (raw_path[1] == '/') {
            return cleft_path_join(out, out_sz, home, raw_path + 2) == CLEFT_OK;
        }
        snprintf(out, out_sz, "%s", home);
        return true;
    }
    if (raw_path[0] == '/') {
        snprintf(out, out_sz, "%s", raw_path);
        return true;
    }
    if (base_dir != NULL && base_dir[0] != '\0') {
        return cleft_path_join(out, out_sz, base_dir, raw_path) == CLEFT_OK;
    }
    snprintf(out, out_sz, "%s", raw_path);
    return true;
}

static bool global_attributes_path(const cleft_config *cfg, const char *base_dir, char *out, size_t out_sz) {
    if (cfg->attributes_file[0] != '\0') {
        return resolve_attr_file_path(cfg->attributes_file, base_dir, out, out_sz);
    }
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg != NULL && xdg[0] != '\0') {
        return cleft_path_join(out, out_sz, xdg, "git/attributes") == CLEFT_OK;
    }
    const char *home = getenv("HOME");
    if (home != NULL && home[0] != '\0') {
        return cleft_path_join(out, out_sz, home, ".config/git/attributes") == CLEFT_OK;
    }
    return false;
}

static unsigned attr_file_rules(const char *path, bool crlf_checkout) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(path, &raw, &len) != CLEFT_OK) {
        return 0u;
    }
    unsigned mask = cleft_attr_blob_rules(raw, len, crlf_checkout);
    free(raw);
    return mask;
}

static unsigned attr_oid_rules(cleft_odb *odb, const cleft_oid *oid, bool crlf_checkout) {
    cleft_obj_type type = CLEFT_OBJ_NONE;
    uint8_t *buf = NULL;
    size_t len = 0;
    unsigned mask = CLEFT_ATTR_RULE_CHECKOUT;
    if (cleft_odb_read(odb, oid, &type, &buf, &len) == CLEFT_OK && type == CLEFT_OBJ_BLOB) {
        mask = cleft_attr_blob_rules(buf, len, crlf_checkout);
    }
    free(buf);
    return mask;
}

typedef enum {
    ENV_BOOL_FALSE = 0,
    ENV_BOOL_TRUE = 1,
    ENV_BOOL_INVALID = -1
} env_bool_state;

static bool str_eq_ascii_ci(const char *a, const char *b) {
    while (*a != '\0' && *b != '\0') {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') {
            ca = (unsigned char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (unsigned char)(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return *a == '\0' && *b == '\0';
}

static env_bool_state git_attr_nosystem_state(void) {
    const char *v = getenv("GIT_ATTR_NOSYSTEM");
    if (v == NULL || v[0] == '\0') {
        return ENV_BOOL_FALSE;
    }
    if (str_eq_ascii_ci(v, "true") || str_eq_ascii_ci(v, "yes") || str_eq_ascii_ci(v, "on")) {
        return ENV_BOOL_TRUE;
    }
    if (str_eq_ascii_ci(v, "false") || str_eq_ascii_ci(v, "no") || str_eq_ascii_ci(v, "off")) {
        return ENV_BOOL_FALSE;
    }
    errno = 0;
    char *end = NULL;
    long long n = strtoll(v, &end, 0);
    if (end != v && errno == 0) {
        if (*end == 'k' || *end == 'K' || *end == 'm' || *end == 'M' || *end == 'g' || *end == 'G') {
            end++;
        }
        if (*end == '\0') {
            return n != 0 ? ENV_BOOL_TRUE : ENV_BOOL_FALSE;
        }
    }
    return ENV_BOOL_INVALID;
}

static unsigned system_attr_rules(bool crlf_checkout) {
    if (git_attr_nosystem_state() == ENV_BOOL_TRUE) {
        return 0u;
    }
    struct stat st;
    if (stat("/etc/gitattributes", &st) != 0 || !S_ISREG(st.st_mode)) {
        return 0u;
    }
    return attr_file_rules("/etc/gitattributes", crlf_checkout);
}

static unsigned repo_external_attr_rules(const cleft_config *cfg, const char *common_dir, const char *wt_dir) {
    bool crlf_checkout = cfg->autocrlf || cfg->eol_crlf;
    unsigned mask = crlf_checkout ? CLEFT_ATTR_RULE_CHECKOUT : 0u;
    if ((mask & CLEFT_ATTR_RULE_CHECKOUT) != 0u) {
        return mask;
    }
    mask |= system_attr_rules(crlf_checkout);
    if ((mask & CLEFT_ATTR_RULE_CHECKOUT) != 0u) {
        return mask;
    }
    char attr_path[CLEFT_PATH_MAX];
    if (global_attributes_path(cfg, wt_dir, attr_path, sizeof(attr_path))) {
        mask |= attr_file_rules(attr_path, crlf_checkout);
        if ((mask & CLEFT_ATTR_RULE_CHECKOUT) != 0u) {
            return mask;
        }
    }
    if (common_dir != NULL && common_dir[0] != '\0' &&
        cleft_path_join(attr_path, sizeof(attr_path), common_dir, "info/attributes") == CLEFT_OK) {
        mask |= attr_file_rules(attr_path, crlf_checkout);
    }
    return mask;
}

static unsigned index_attr_rules(cleft_odb *odb, const cleft_index *index, unsigned external_rules, bool crlf_checkout) {
    unsigned mask = external_rules;
    if ((mask & CLEFT_ATTR_RULE_CHECKOUT) != 0u) {
        return mask;
    }
    for (size_t i = 0; i < index->count; i++) {
        const cleft_index_entry *e = &index->entries[i];
        if (path_is_gitattributes(e->path, e->path_len)) {
            mask |= attr_oid_rules(odb, &e->oid, crlf_checkout);
            if ((mask & CLEFT_ATTR_RULE_CHECKOUT) != 0u) {
                return mask;
            }
        }
    }
    return mask;
}

static bool read_git_dir_branch(const char *git_dir, char *branch_out, size_t branch_sz) {
    branch_out[0] = '\0';
    if (git_dir == NULL || git_dir[0] == '\0') {
        return false;
    }
    char head_path[CLEFT_PATH_MAX];
    if (cleft_path_join(head_path, sizeof(head_path), git_dir, "HEAD") != CLEFT_OK) {
        return false;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(head_path, &raw, &len) != CLEFT_OK) {
        return false;
    }
    while (len > 0 && (raw[len - 1] == '\n' || raw[len - 1] == '\r' || raw[len - 1] == ' ' || raw[len - 1] == '\t')) {
        len--;
    }
    static const char prefix[] = "ref: refs/heads/";
    size_t plen = sizeof(prefix) - 1;
    bool ok = false;
    if (len > plen && memcmp(raw, prefix, plen) == 0) {
        size_t blen = len - plen;
        if (blen < branch_sz) {
            memcpy(branch_out, raw + plen, blen);
            branch_out[blen] = '\0';
            ok = true;
        }
    }
    free(raw);
    return ok;
}

static void load_donor_config(
    const cleft_config *fallback_cfg,
    const char *common_dir,
    const cleft_donor_wt *donor,
    cleft_config *out_cfg
) {
    char donor_git_dir[CLEFT_PATH_MAX];
    if (common_dir == NULL || common_dir[0] == '\0' ||
        donor->index_path[0] == '\0' ||
        cleft_path_dirname(donor->index_path, donor_git_dir, sizeof(donor_git_dir)) != CLEFT_OK) {
        *out_cfg = *fallback_cfg;
        return;
    }
    char donor_branch[CLEFT_PATH_MAX];
    const char *branch_arg = read_git_dir_branch(donor_git_dir, donor_branch, sizeof(donor_branch)) ? donor_branch : NULL;
    if (cleft_config_load_ex(donor_git_dir, common_dir, donor->root_dir, branch_arg, out_cfg, NULL) != CLEFT_OK) {
        *out_cfg = *fallback_cfg;
    }
}

static bool attr_config_requires_fallback(const cleft_config *cfg) {
    const char *attr_src = getenv("GIT_ATTR_SOURCE");
    if (attr_src != NULL && attr_src[0] != '\0') {
        return true;
    }
    if (git_attr_nosystem_state() == ENV_BOOL_INVALID) {
        return true;
    }
    if (cfg->attributes_file[0] != '\0' &&
        cfg->attributes_file[0] != '/' &&
        !(cfg->attributes_file[0] == '~' &&
          (cfg->attributes_file[1] == '/' || cfg->attributes_file[1] == '\0'))) {
        return true;
    }
    return false;
}

static int apply_gitattributes(
    const cleft_config *cfg,
    cleft_odb *odb,
    const char *common_dir,
    const char *src_wt_dir,
    const cleft_oid *target_commit_oid,
    cleft_plan *plan
) {
    if (attr_config_requires_fallback(cfg)) {
        return CLEFT_ERR_FALLBACK;
    }
    bool crlf_checkout = cfg->autocrlf || cfg->eol_crlf;
    unsigned rules = repo_external_attr_rules(cfg, common_dir, src_wt_dir);
    if ((rules & CLEFT_ATTR_RULE_CHECKOUT) == 0u && plan->has_gitattributes) {
        for (size_t i = 0; i < plan->count; i++) {
            const cleft_target_entry *te = &plan->entries[i];
            if (path_is_gitattributes(te->path, te->path_len)) {
                rules |= attr_oid_rules(odb, &te->oid, crlf_checkout);
                if ((rules & CLEFT_ATTR_RULE_CHECKOUT) != 0u) {
                    break;
                }
            }
        }
    }
    if ((rules & CLEFT_ATTR_RULE_CHECKOUT) == 0u) {
        return CLEFT_OK;
    }

    cleft_buf stdin_paths;
    cleft_buf_init(&stdin_paths);
    size_t regular_count = 0;
    for (size_t i = 0; i < plan->count; i++) {
        const cleft_target_entry *te = &plan->entries[i];
        if (te->action == CLEFT_ACT_SKIP_SPARSE || (te->mode != 0100644u && te->mode != 0100755u)) {
            continue;
        }
        if (cleft_buf_append(&stdin_paths, te->path, te->path_len + 1) != CLEFT_OK) {
            cleft_buf_free(&stdin_paths);
            return CLEFT_ERR_NOMEM;
        }
        regular_count++;
    }
    if (regular_count == 0) {
        cleft_buf_free(&stdin_paths);
        return CLEFT_OK;
    }

    char commit_hex[CLEFT_OID_MAX_HEXSZ + 1];
    cleft_oid_to_hex(target_commit_oid, commit_hex);
    char source_arg[CLEFT_OID_MAX_HEXSZ + 16];
    snprintf(source_arg, sizeof(source_arg), "--source=%s", commit_hex);

    char resolved_attr[CLEFT_PATH_MAX];
    char attr_cfg_arg[CLEFT_PATH_MAX + 32];
    const char *argv_src[20];
    size_t ak = 0;
    if (cfg->attributes_file[0] != '\0') {
        if (resolve_attr_file_path(cfg->attributes_file, src_wt_dir, resolved_attr, sizeof(resolved_attr))) {
            char abs_attr[CLEFT_PATH_MAX];
            if (resolved_attr[0] != '/' &&
                cleft_path_make_abs(resolved_attr, abs_attr, sizeof(abs_attr)) == CLEFT_OK) {
                snprintf(resolved_attr, sizeof(resolved_attr), "%s", abs_attr);
            }
            snprintf(attr_cfg_arg, sizeof(attr_cfg_arg), "core.attributesFile=%s", resolved_attr);
            argv_src[ak++] = "-c";
            argv_src[ak++] = attr_cfg_arg;
        }
    } else {
        struct stat ast;
        if (global_attributes_path(cfg, src_wt_dir, resolved_attr, sizeof(resolved_attr)) &&
            stat(resolved_attr, &ast) == 0) {
            snprintf(attr_cfg_arg, sizeof(attr_cfg_arg), "core.attributesFile=%s", resolved_attr);
        } else {
            snprintf(attr_cfg_arg, sizeof(attr_cfg_arg), "core.attributesFile=/dev/null");
        }
        argv_src[ak++] = "-c";
        argv_src[ak++] = attr_cfg_arg;
    }
    argv_src[ak++] = "-c";
    argv_src[ak++] = cfg->ignore_case ? "core.ignoreCase=true" : "core.ignoreCase=false";
    argv_src[ak++] = "check-attr";
    argv_src[ak++] = source_arg;
    argv_src[ak++] = "-z";
    argv_src[ak++] = "--stdin";
    argv_src[ak++] = "filter";
    argv_src[ak++] = "ident";
    argv_src[ak++] = "working-tree-encoding";
    argv_src[ak++] = "eol";
    argv_src[ak++] = "text";
    argv_src[ak++] = "crlf";
    argv_src[ak] = NULL;

    cleft_buf out;
    cleft_buf_init(&out);
    int rc = cleft_run_git(src_wt_dir, argv_src, &out, NULL, stdin_paths.data, stdin_paths.len);
    cleft_buf_free(&stdin_paths);
    if (rc != 0) {
        cleft_buf_free(&out);
        return CLEFT_ERR_FALLBACK;
    }

    size_t pos = 0;
    size_t cur_idx = 0;
    bool cur_needs_conv = false;
    bool cur_text_unset = false;
    bool cur_text_set = false;
    const char *cur_path = NULL;

    while (pos < out.len) {
        const char *p = out.data + pos;
        size_t plen = strlen(p);
        pos += plen + 1;
        if (pos >= out.len) {
            break;
        }
        const char *attr = out.data + pos;
        size_t alen = strlen(attr);
        pos += alen + 1;
        if (pos >= out.len) {
            break;
        }
        const char *val = out.data + pos;
        size_t vlen = strlen(val);
        pos += vlen + 1;

        if (cur_path == NULL || strcmp(cur_path, p) != 0) {
            if (cur_path != NULL && (cur_needs_conv || ((cfg->autocrlf || cfg->eol_crlf) && !cur_text_unset))) {
                plan->entries[cur_idx].action = CLEFT_ACT_ATTR_CHECKOUT;
                plan->attr_checkout_count++;
            }
            cur_path = p;
            cur_needs_conv = false;
            cur_text_unset = false;
            cur_text_set = false;
            while (cur_idx < plan->count && strcmp(plan->entries[cur_idx].path, p) != 0) {
                cur_idx++;
            }
            if (cur_idx >= plan->count) {
                break;
            }
        }
        bool is_active = strcmp(val, "unspecified") != 0 && strcmp(val, "unset") != 0;
        if (strcmp(attr, "filter") == 0 && is_active) {
            cur_needs_conv = true;
        } else if (strcmp(attr, "ident") == 0 && strcmp(val, "set") == 0) {
            cur_needs_conv = true;
        } else if (strcmp(attr, "working-tree-encoding") == 0 && is_active) {
            cur_needs_conv = true;
        } else if (strcmp(attr, "eol") == 0 && strcmp(val, "crlf") == 0) {
            cur_needs_conv = true;
        } else if (strcmp(attr, "text") == 0) {
            if (strcmp(val, "unset") == 0) {
                cur_text_unset = true;
            } else if (is_active) {
                cur_text_set = true;
            }
        } else if (strcmp(attr, "crlf") == 0 && strcmp(val, "unset") == 0) {
            cur_text_unset = true;
        }
        if (cur_text_set && (cfg->autocrlf || cfg->eol_crlf)) {
            cur_needs_conv = true;
        }
    }
    if (cur_path != NULL && cur_idx < plan->count &&
        (cur_needs_conv || ((cfg->autocrlf || cfg->eol_crlf) && !cur_text_unset))) {
        plan->entries[cur_idx].action = CLEFT_ACT_ATTR_CHECKOUT;
        plan->attr_checkout_count++;
    }

    cleft_buf_free(&out);
    return CLEFT_OK;
}

int cleft_plan_build(
    const cleft_config *cfg,
    cleft_odb *odb,
    const char *common_dir,
    const char *src_git_dir,
    const char *src_wt_dir,
    const cleft_oid *head_tree_oid,
    const cleft_oid *target_commit_oid,
    const cleft_oid *target_tree_oid,
    const cleft_donor_wt *donors,
    size_t donor_count,
    cleft_plan *plan
) {
    memset(plan, 0, sizeof(*plan));
    if (attr_config_requires_fallback(cfg)) {
        return CLEFT_ERR_FALLBACK;
    }
    cleft_arena_init(&plan->arena, 262144);

    const cleft_index *src_idx = (donor_count > 0 && donors[0].loaded) ? &donors[0].index : NULL;
    bool src_idx_matches_head = src_idx != NULL &&
                                !src_idx->has_unmerged &&
                                !src_idx->has_split_or_sparse &&
                                src_idx->has_root_tree &&
                                head_tree_oid != NULL &&
                                cleft_oid_eq(&src_idx->root_tree_oid, head_tree_oid);

    int rc = walk_tree_diff(
        odb,
        src_idx,
        src_idx_matches_head,
        head_tree_oid,
        target_tree_oid,
        "",
        0,
        plan
    );
    if (rc != CLEFT_OK) {
        cleft_plan_free(plan);
        return rc;
    }

    if (plan->count > 1) {
        bool already_sorted = true;
        for (size_t i = 1; i < plan->count; i++) {
            if (cleft_plan_sort_cmp_paths(
                    plan->entries[i - 1].path, plan->entries[i - 1].path_len,
                    plan->entries[i].path, plan->entries[i].path_len) > 0) {
                already_sorted = false;
                break;
            }
        }
        if (!already_sorted) {
            qsort(plan->entries, plan->count, sizeof(cleft_target_entry), target_entry_cmp);
        }
    }

    rc = apply_sparse_checkout(cfg, src_git_dir, common_dir, plan);
    if (rc != CLEFT_OK) {
        cleft_plan_free(plan);
        return rc;
    }

    const cleft_index *path_donor = NULL;
    size_t total_donor_entries = 0;
    for (size_t d = 0; d < donor_count; d++) {
        if (donors[d].loaded) {
            total_donor_entries += donors[d].index.count;
        }
    }
    oid_map omap;
    memset(&omap, 0, sizeof(omap));
    if (total_donor_entries > 0) {
        if (oid_map_init(&omap, total_donor_entries) != CLEFT_OK) {
            cleft_plan_free(plan);
            return CLEFT_ERR_NOMEM;
        }
        for (size_t d = 0; d < donor_count; d++) {
            if (!donors[d].loaded) {
                continue;
            }
            const cleft_index *didx = &donors[d].index;
            cleft_config donor_cfg;
            load_donor_config(cfg, common_dir, &donors[d], &donor_cfg);
            bool donor_crlf = donor_cfg.autocrlf || donor_cfg.eol_crlf;
            unsigned donor_ext = repo_external_attr_rules(&donor_cfg, common_dir, donors[d].root_dir);
            unsigned donor_rules = index_attr_rules(odb, didx, donor_ext, donor_crlf);
            if ((donor_rules & CLEFT_ATTR_RULE_CHECKOUT) != 0u) {
                continue;
            }
            if (d == 0) {
                path_donor = didx;
            }
            for (size_t i = 0; i < didx->count; i++) {
                const cleft_index_entry *e = &didx->entries[i];
                if ((e->mode == 0100644u || e->mode == 0100755u) &&
                    cleft_index_entry_is_certifiable(e, &didx->index_mtime)) {
                    oid_map_insert(&omap, (uint16_t)d, e);
                }
            }
        }
    }

    size_t path_cursor = 0;
    for (size_t i = 0; i < plan->count; i++) {
        cleft_target_entry *te = &plan->entries[i];
        if (te->action == CLEFT_ACT_SKIP_SPARSE) {
            continue;
        }
        if (te->mode == 0120000u) {
            te->action = CLEFT_ACT_SYMLINK;
            continue;
        }
        if (te->mode == 0160000u) {
            te->action = CLEFT_ACT_GITLINK;
            continue;
        }
        bool have_blob_sz = false;
        bool blob_sz_ok = false;
        uint64_t blob_sz = 0;
        if (path_donor != NULL) {
            const cleft_index_entry *pe = match_sorted_path(path_donor, &path_cursor, te->path, te->path_len);
            if (pe != NULL &&
                (pe->mode == 0100644u || pe->mode == 0100755u) &&
                cleft_oid_eq(&pe->oid, &te->oid) &&
                cleft_index_entry_is_certifiable(pe, &src_idx->index_mtime)) {
                have_blob_sz = true;
                blob_sz_ok = cleft_odb_blob_size(odb, &te->oid, &blob_sz) == CLEFT_OK;
                if (blob_sz_ok && blob_sz == (uint64_t)pe->file_size) {
                    te->action = CLEFT_ACT_CLONE_PATH;
                    te->donor_wt_idx = 0;
                    te->donor_entry = pe;
                    continue;
                }
            }
        }
        const oid_map_slot *slot = oid_map_find(&omap, &te->oid);
        if (slot != NULL) {
            if (!have_blob_sz) {
                have_blob_sz = true;
                blob_sz_ok = cleft_odb_blob_size(odb, &te->oid, &blob_sz) == CLEFT_OK;
            }
            if (blob_sz_ok && blob_sz == (uint64_t)slot->entry->file_size) {
                te->action = CLEFT_ACT_CLONE_OID;
                te->donor_wt_idx = slot->donor_wt_idx;
                te->donor_entry = slot->entry;
                continue;
            }
        }
        te->action = CLEFT_ACT_MATERIALIZE;
    }

    oid_map_free(&omap);

    if (cfg->ignore_case) {
        detect_case_collisions(plan);
    }

    rc = apply_gitattributes(cfg, odb, common_dir, src_wt_dir, target_commit_oid, plan);
    if (rc != CLEFT_OK) {
        cleft_plan_free(plan);
        return rc;
    }

    return CLEFT_OK;
}

void cleft_plan_free(cleft_plan *plan) {
    free(plan->entries);
    cleft_arena_free(&plan->arena);
    memset(plan, 0, sizeof(*plan));
}
