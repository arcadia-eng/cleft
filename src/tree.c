#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "tree.h"
#include "util.h"

#include <ctype.h>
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

static bool sparse_rule_matches_path(const char *path, const sparse_rule *r) {
    char dir_buf[CLEFT_PATH_MAX];
    const char *slash = strchr(path, '/');
    while (slash != NULL) {
        size_t dlen = (size_t)(slash - path);
        if (dlen > 0 && dlen < sizeof(dir_buf)) {
            memcpy(dir_buf, path, dlen);
            dir_buf[dlen] = '\0';
            if (cleft_gitignore_match_path(r->pat, dir_buf, r->anchored, true, r->dir_only)) {
                return true;
            }
        }
        slash = strchr(slash + 1, '/');
    }
    if (r->dir_only) {
        return false;
    }
    return cleft_gitignore_match_path(r->pat, path, r->anchored, false, false);
}

static bool sparse_match_cone(const char *path, const sparse_rule *rules, size_t nrules) {
    bool included = false;
    bool is_top_level = strchr(path, '/') == NULL;
    for (size_t i = 0; i < nrules; i++) {
        const sparse_rule *r = &rules[i];
        if (r->anchored && r->pat_len == 1 && r->pat[0] == '*') {
            if (!r->dir_only && !r->negated) {
                included = true;
                continue;
            }
            if (r->dir_only && r->negated) {
                if (!is_top_level) {
                    included = false;
                }
                continue;
            }
        }
        if (r->anchored && r->dir_only && r->negated &&
            r->pat_len >= 2 && r->pat[r->pat_len - 1] == '*' && r->pat[r->pat_len - 2] == '/' &&
            !pattern_has_meta(r->pat, r->pat_len - 1)) {
            size_t prefix_len = r->pat_len - 1;
            if (strncmp(path, r->pat, prefix_len) == 0 && strchr(path + prefix_len, '/') != NULL) {
                included = false;
            }
            continue;
        }
        if (r->anchored && r->dir_only && !r->has_meta) {
            if (strncmp(path, r->pat, r->pat_len) == 0 && path[r->pat_len] == '/') {
                included = !r->negated;
            }
            continue;
        }
        if (sparse_rule_matches_path(path, r)) {
            included = !r->negated;
        }
    }
    return included;
}

static bool sparse_match_noncone(const char *path, const sparse_rule *rules, size_t nrules) {
    bool included = false;
    for (size_t i = 0; i < nrules; i++) {
        if (sparse_rule_matches_path(path, &rules[i])) {
            included = !rules[i].negated;
        }
    }
    return included;
}

static size_t parse_sparse_rules(const uint8_t *raw, size_t len, sparse_rule **rules_out) {
    sparse_rule *rules = NULL;
    size_t nrules = 0;
    size_t cap = 0;
    size_t i = 0;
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
        bool anchored = l > 0 && raw[start] == '/';
        if (anchored) {
            start++;
            l--;
        }
        if (l == 0) {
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
        pat[l] = '\0';
        rules[nrules].pat = pat;
        rules[nrules].pat_len = l;
        rules[nrules].negated = neg;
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

bool cleft_sparse_match_rules(const char *rules_text, size_t rules_len, bool cone, const char *path) {
    sparse_rule *rules = NULL;
    size_t nrules = parse_sparse_rules((const uint8_t *)rules_text, rules_len, &rules);
    if (nrules == 0) {
        free_sparse_rules(rules, nrules);
        return true;
    }
    bool keep = cone
        ? sparse_match_cone(path, rules, nrules)
        : sparse_match_noncone(path, rules, nrules);
    free_sparse_rules(rules, nrules);
    return keep;
}

static void apply_sparse_checkout(const cleft_config *cfg, const char *src_git_dir, const char *common_dir, cleft_plan *plan) {
    if (!cfg->sparse_checkout) {
        return;
    }
    char spath[CLEFT_PATH_MAX];
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_path_join(spath, sizeof(spath), src_git_dir, "info/sparse-checkout") != CLEFT_OK ||
        cleft_read_entire_file(spath, &raw, &len) != CLEFT_OK) {
        if (cleft_path_join(spath, sizeof(spath), common_dir, "info/sparse-checkout") != CLEFT_OK ||
            cleft_read_entire_file(spath, &raw, &len) != CLEFT_OK) {
            return;
        }
    }
    sparse_rule *rules = NULL;
    size_t nrules = parse_sparse_rules(raw, len, &rules);
    free(raw);
    if (nrules == 0) {
        free_sparse_rules(rules, nrules);
        return;
    }
    for (size_t k = 0; k < plan->count; k++) {
        cleft_target_entry *te = &plan->entries[k];
        bool keep = cfg->sparse_checkout_cone
            ? sparse_match_cone(te->path, rules, nrules)
            : sparse_match_noncone(te->path, rules, nrules);
        if (!keep) {
            te->action = CLEFT_ACT_SKIP_SPARSE;
        }
    }
    free_sparse_rules(rules, nrules);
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

static bool attr_token_has_checkout_rule(const char *tok, size_t len) {
    if (len == 0 || tok[0] == '-' || tok[0] == '!') {
        return false;
    }
    if (len >= 7 && memcmp(tok, "filter=", 7) == 0) {
        return true;
    }
    if (len >= 21 && memcmp(tok, "working-tree-encoding", 21) == 0) {
        return true;
    }
    if (len >= 4 && memcmp(tok, "eol=", 4) == 0) {
        return true;
    }
    if (len == 5 && memcmp(tok, "ident", 5) == 0) {
        return true;
    }
    if ((len == 4 && memcmp(tok, "text", 4) == 0) || (len > 5 && memcmp(tok, "text=", 5) == 0)) {
        return true;
    }
    if ((len == 4 && memcmp(tok, "crlf", 4) == 0) || (len > 5 && memcmp(tok, "crlf=", 5) == 0)) {
        return true;
    }
    return false;
}

static bool attr_blob_has_checkout_rules(const uint8_t *data, size_t len) {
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
            return true;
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
            if (pos > tstart && attr_token_has_checkout_rule((const char *)(data + start + tstart), pos - tstart)) {
                return true;
            }
        }
    }
    return false;
}

static bool global_attributes_path(const cleft_config *cfg, char *out, size_t out_sz) {
    if (cfg->attributes_file[0] != '\0') {
        snprintf(out, out_sz, "%s", cfg->attributes_file);
        return true;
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

static bool attr_file_has_checkout_rules(const char *path) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(path, &raw, &len) != CLEFT_OK) {
        return false;
    }
    bool hit = attr_blob_has_checkout_rules(raw, len);
    free(raw);
    return hit;
}

static bool attr_oid_has_checkout_rules(cleft_odb *odb, const cleft_oid *oid) {
    cleft_obj_type type = CLEFT_OBJ_NONE;
    uint8_t *buf = NULL;
    size_t len = 0;
    bool check = cleft_odb_read(odb, oid, &type, &buf, &len) != CLEFT_OK ||
                 type != CLEFT_OBJ_BLOB || attr_blob_has_checkout_rules(buf, len);
    free(buf);
    return check;
}

static bool repo_has_external_attr_rules(const cleft_config *cfg, const char *common_dir) {
    if (cfg->autocrlf || cfg->eol_crlf) {
        return true;
    }
    char attr_path[CLEFT_PATH_MAX];
    if (cleft_path_join(attr_path, sizeof(attr_path), common_dir, "info/attributes") == CLEFT_OK &&
        attr_file_has_checkout_rules(attr_path)) {
        return true;
    }
    if (global_attributes_path(cfg, attr_path, sizeof(attr_path)) &&
        attr_file_has_checkout_rules(attr_path)) {
        return true;
    }
    return false;
}

static bool index_may_have_filtered_bytes(cleft_odb *odb, const cleft_index *index, bool external_attr_rules) {
    if (external_attr_rules) {
        return true;
    }
    for (size_t i = 0; i < index->count; i++) {
        const cleft_index_entry *e = &index->entries[i];
        if (path_is_gitattributes(e->path, e->path_len) && attr_oid_has_checkout_rules(odb, &e->oid)) {
            return true;
        }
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
    bool need_check = repo_has_external_attr_rules(cfg, common_dir);
    if (!need_check && plan->has_gitattributes) {
        for (size_t i = 0; i < plan->count; i++) {
            const cleft_target_entry *te = &plan->entries[i];
            if (path_is_gitattributes(te->path, te->path_len) && attr_oid_has_checkout_rules(odb, &te->oid)) {
                need_check = true;
                break;
            }
        }
    }
    if (!need_check) {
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

    cleft_buf out;
    cleft_buf_init(&out);
    const char *argv_src[] = {
        "check-attr", source_arg, "-z", "--stdin",
        "filter", "ident", "working-tree-encoding", "eol", "text", "crlf",
        NULL
    };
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

    const cleft_index *path_donor = NULL;
    size_t total_donor_entries = 0;
    for (size_t d = 0; d < donor_count; d++) {
        if (donors[d].loaded) {
            total_donor_entries += donors[d].index.count;
        }
    }
    oid_map omap;
    memset(&omap, 0, sizeof(omap));
    bool external_attr_rules = repo_has_external_attr_rules(cfg, common_dir);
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
            if (index_may_have_filtered_bytes(odb, didx, external_attr_rules)) {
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
        if (te->mode == 0120000u) {
            te->action = CLEFT_ACT_SYMLINK;
            continue;
        }
        if (te->mode == 0160000u) {
            te->action = CLEFT_ACT_GITLINK;
            continue;
        }
        if (path_donor != NULL) {
            const cleft_index_entry *pe = match_sorted_path(path_donor, &path_cursor, te->path, te->path_len);
            if (pe != NULL &&
                (pe->mode == 0100644u || pe->mode == 0100755u) &&
                cleft_oid_eq(&pe->oid, &te->oid) &&
                cleft_index_entry_is_certifiable(pe, &src_idx->index_mtime)) {
                te->action = CLEFT_ACT_CLONE_PATH;
                te->donor_wt_idx = 0;
                te->donor_entry = pe;
                continue;
            }
        }
        const oid_map_slot *slot = oid_map_find(&omap, &te->oid);
        if (slot != NULL) {
            te->action = CLEFT_ACT_CLONE_OID;
            te->donor_wt_idx = slot->donor_wt_idx;
            te->donor_entry = slot->entry;
            continue;
        }
        te->action = CLEFT_ACT_MATERIALIZE;
    }

    oid_map_free(&omap);

    apply_sparse_checkout(cfg, src_git_dir, common_dir, plan);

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
