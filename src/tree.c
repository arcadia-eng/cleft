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
#include <unistd.h>

#if defined(__clang__)
#define CLEFT_TREE_COLD __attribute__((cold, minsize))
#else
#define CLEFT_TREE_COLD __attribute__((cold))
#endif

typedef struct {
    const cleft_index_entry *entry;
    uint16_t donor_wt_idx;
} oid_map_slot;

typedef struct {
    oid_map_slot *slots;
    size_t mask;
} oid_map;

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
    return CLEFT_OK;
}

static oid_map_slot *oid_map_slot_for(const oid_map *m, const cleft_oid *oid) {
    size_t idx = (size_t)cleft_get_be64(oid->bytes) & m->mask;
    for (;;) {
        oid_map_slot *s = &m->slots[idx];
        if (s->entry == NULL || cleft_oid_eq(&s->entry->oid, oid)) {
            return s;
        }
        idx = (idx + 1) & m->mask;
    }
}

int cleft_plan_sort_cmp_paths(const char *a, size_t alen, const char *b, size_t blen) {
    size_t minl = alen < blen ? alen : blen;
    int c = memcmp(a, b, minl);
    return c != 0 ? c : (alen > blen) - (alen < blen);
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
    return len >= 14 &&
           (len == 14 || (len > 15 && path[len - 15] == '/')) &&
           memcmp(path + len - 14, ".gitattributes", 14) == 0;
}

static int plan_push(cleft_plan *plan, const char *path, size_t path_len, uint32_t mode, const cleft_oid *oid) {
    if (!cleft_path_is_safe(path, path_len)) {
        return CLEFT_ERR_FORMAT;
    }
    if (!cleft_vec_grow((void **)&plan->entries, &plan->cap, plan->count + 1, sizeof(cleft_target_entry), 1024)) {
        return CLEFT_ERR_NOMEM;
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
    size_t cap = 0;
    size_t cnt = 0;
    raw_tree_item *items = NULL;
    int rc = CLEFT_ERR_FORMAT;
    size_t pos = 0;
    while (pos < len) {
        uint32_t mode = 0;
        size_t mstart = pos;
        while (pos < len && buf[pos] != ' ') {
            if (buf[pos] < '0' || buf[pos] > '7') {
                goto fail;
            }
            mode = (mode << 3) | (uint32_t)(buf[pos++] - '0');
        }
        if (pos == mstart || pos >= len) {
            goto fail;
        }
        pos++;
        const uint8_t *nul = memchr(buf + pos, '\0', len - pos);
        if (nul == NULL) {
            goto fail;
        }
        const char *name = (const char *)(buf + pos);
        size_t nlen = (size_t)(nul - (buf + pos));
        pos = (size_t)(nul - buf) + 1;
        if (pos + rawsz > len || nlen == 0) {
            goto fail;
        }
        if (!cleft_vec_grow((void **)&items, &cap, cnt + 1, sizeof(raw_tree_item), 64)) {
            rc = CLEFT_ERR_NOMEM;
            goto fail;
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
fail:
    free(items);
    return rc;
}

static int load_tree_items(cleft_odb *odb, const cleft_oid *oid, uint8_t **buf_out, raw_tree_item **items_out, size_t *cnt_out) {
    cleft_obj_type otype = CLEFT_OBJ_NONE;
    uint8_t *buf = NULL;
    size_t len = 0;
    int rc = cleft_odb_read(odb, oid, &otype, &buf, &len);
    if (rc == CLEFT_OK && otype != CLEFT_OBJ_TREE) {
        rc = CLEFT_ERR_FORMAT;
    }
    if (rc == CLEFT_OK) {
        rc = parse_tree_items(buf, len, odb->hash_alg, items_out, cnt_out);
    }
    if (rc != CLEFT_OK) {
        free(buf);
        return rc;
    }
    *buf_out = buf;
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

static int copy_subtree_from_index(cleft_plan *plan, const cleft_index *src_idx, char *path_buf, size_t plen) {
    size_t blen = 0;
    size_t start = 0;
    if (plen > 0) {
        if (plen + 2 > CLEFT_PATH_MAX) {
            return CLEFT_ERR_FORMAT;
        }
        path_buf[plen] = '/';
        blen = plen + 1;
        start = index_lower_bound(src_idx, path_buf, blen);
    }
    int rc = CLEFT_OK;
    for (size_t i = start; i < src_idx->count; i++) {
        const cleft_index_entry *e = &src_idx->entries[i];
        if (blen > 0 && (e->path_len <= blen || memcmp(e->path, path_buf, blen) != 0)) {
            break;
        }
        rc = plan_push(plan, e->path, e->path_len, e->mode, &e->oid);
        if (rc != CLEFT_OK) {
            break;
        }
    }
    path_buf[plen] = '\0';
    return rc;
}

static int walk_tree_diff(
    cleft_odb *odb,
    const cleft_index *src_idx,
    bool src_idx_matches_src_tree,
    const cleft_oid *src_tree_oid,
    const cleft_oid *dst_tree_oid,
    char *path_buf,
    size_t prefix_len,
    cleft_plan *plan
) {
    if (src_idx_matches_src_tree && src_tree_oid != NULL && cleft_oid_eq(src_tree_oid, dst_tree_oid)) {
        return copy_subtree_from_index(plan, src_idx, path_buf, prefix_len);
    }

    uint8_t *dbuf = NULL;
    raw_tree_item *ditems = NULL;
    size_t dcnt = 0;
    int rc = load_tree_items(odb, dst_tree_oid, &dbuf, &ditems, &dcnt);
    if (rc != CLEFT_OK) {
        return rc;
    }

    uint8_t *sbuf = NULL;
    raw_tree_item *sitems = NULL;
    size_t scnt = 0;
    if (src_idx_matches_src_tree && src_tree_oid != NULL) {
        (void)load_tree_items(odb, src_tree_oid, &sbuf, &sitems, &scnt);
    }

    size_t si = 0;
    size_t off = prefix_len > 0 ? prefix_len + 1 : 0;
    for (size_t di = 0; di < dcnt; di++) {
        const raw_tree_item *d = &ditems[di];
        int scmp = 1;
        while (si < scnt && (scmp = raw_tree_item_cmp(&sitems[si], d)) < 0) {
            si++;
        }
        const cleft_oid *matched_src_sub = (si < scnt && scmp == 0 && sitems[si].mode == 040000u)
            ? &sitems[si].oid : NULL;
        size_t cplen = off + d->name_len;
        if (cplen >= CLEFT_PATH_MAX) {
            rc = CLEFT_ERR_FORMAT;
            break;
        }
        if (prefix_len > 0) {
            path_buf[prefix_len] = '/';
        }
        memcpy(path_buf + off, d->name, d->name_len);
        path_buf[cplen] = '\0';

        if (d->mode == 040000u) {
            rc = walk_tree_diff(odb, src_idx, src_idx_matches_src_tree, matched_src_sub, &d->oid, path_buf, cplen, plan);
        } else {
            rc = plan_push(plan, path_buf, cplen, d->mode == 0100664u ? 0100644u : d->mode, &d->oid);
        }
        path_buf[prefix_len] = '\0';
        if (rc != CLEFT_OK) {
            break;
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

typedef enum {
    CONE_RULE_NONE = 0,
    CONE_RULE_RECURSIVE = 1,
    CONE_RULE_PARENT = 2
} cone_rule_kind;

typedef struct {
    char *dir;
    size_t len;
    cone_rule_kind kind;
} cone_rule;

typedef struct {
    bool full_cone;
    size_t nrules;
    cone_rule *rules;
} cone_ruleset;

static CLEFT_TREE_COLD void free_cone_ruleset(cone_ruleset *cs) {
    if (cs->rules != NULL) {
        for (size_t i = 0; i < cs->nrules; i++) {
            free(cs->rules[i].dir);
        }
        free(cs->rules);
    }
    memset(cs, 0, sizeof(*cs));
}

static CLEFT_TREE_COLD bool cone_unescape_dir(const char *p, size_t len, char *out, size_t out_sz, size_t *out_len) {
    if (len == 0) {
        return false;
    }
    size_t w = 0;
    for (size_t i = 0; i < len; i++) {
        char c = p[i];
        if (c == '\\') {
            if (++i >= len || p[i] == '\0' || strchr("\\*?[", p[i]) == NULL) {
                return false;
            }
            c = p[i];
        } else if (c == '*' || c == '?' || c == '[') {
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

static CLEFT_TREE_COLD ssize_t cone_find_dir(const cone_ruleset *cs, size_t n, cone_rule_kind kind, const char *dir, size_t len) {
    for (size_t j = n; j > 0; j--) {
        const cone_rule *cr = &cs->rules[j - 1];
        if (cr->kind == kind && cr->len == len && memcmp(cr->dir, dir, len) == 0) {
            return (ssize_t)(j - 1);
        }
    }
    return -1;
}

static CLEFT_TREE_COLD bool build_cone_ruleset(const cleft_pattern_rule *rules, size_t nrules, bool has_empty_slash, cone_ruleset *cs, char *unesc) {
    memset(cs, 0, sizeof(*cs));
    if (has_empty_slash) {
        return false;
    }
    if (nrules == 0) {
        return true;
    }
    cs->nrules = nrules;
    cs->rules = calloc(nrules, sizeof(*cs->rules));
    if (cs->rules == NULL) {
        goto fail;
    }
    for (size_t i = 0; i < nrules; i++) {
        const cleft_pattern_rule *r = &rules[i];
        if (!r->leading_slash) {
            goto fail;
        }
        if (r->pat_len == 1 && r->pat[0] == '*') {
            if (!r->dir_only) {
                if (r->negated) {
                    goto fail;
                }
                cs->full_cone = true;
            } else if (r->negated) {
                cs->full_cone = false;
            }
            continue;
        }
        if (!r->dir_only) {
            goto fail;
        }
        size_t src_len = r->pat_len;
        if (r->negated) {
            if (src_len < 3 || r->pat[src_len - 1] != '*' || r->pat[src_len - 2] != '/') {
                goto fail;
            }
            src_len -= 2;
        }
        size_t ulen = 0;
        if (!cone_unescape_dir(r->pat, src_len, unesc, CLEFT_PATH_MAX, &ulen)) {
            goto fail;
        }
        ssize_t hit = cone_find_dir(cs, i, r->negated ? CONE_RULE_RECURSIVE : CONE_RULE_PARENT, unesc, ulen);
        if (r->negated) {
            if (hit < 0) {
                goto fail;
            }
            cs->rules[hit].kind = CONE_RULE_PARENT;
        } else {
            if (hit >= 0 || (cs->rules[i].dir = cleft_strdup_n(unesc, ulen)) == NULL) {
                goto fail;
            }
            cs->rules[i].len = ulen;
            cs->rules[i].kind = CONE_RULE_RECURSIVE;
        }
    }
    return true;
fail:
    free_cone_ruleset(cs);
    return false;
}

static CLEFT_TREE_COLD int sparse_last_match_exact(const char *path, bool is_dir, const cleft_pattern_rule *rules, size_t nrules) {
    for (size_t i = nrules; i > 0; i--) {
        const cleft_pattern_rule *r = &rules[i - 1];
        if (cleft_gitignore_match_path(r->pat, path, r->anchored, is_dir, r->dir_only)) {
            return r->negated ? -1 : 1;
        }
    }
    return 0;
}

static CLEFT_TREE_COLD bool sparse_match_path(
    const char *path,
    bool use_cone,
    const cone_ruleset *cs,
    const cleft_pattern_rule *rules,
    size_t nrules,
    bool ignore_case,
    char *buf
) {
    if (use_cone && cs->full_cone) {
        return true;
    }
    if (!use_cone && nrules == 0) {
        return false;
    }
    size_t plen = strlen(path);
    if (plen >= CLEFT_PATH_MAX) {
        return false;
    }
    memcpy(buf, path, plen + 1);
    if (ignore_case) {
        cleft_ascii_tolower_buf(buf, plen);
    }
    if (use_cone) {
        const char *last_slash = strrchr(buf, '/');
        if (last_slash == NULL) {
            return true;
        }
        size_t parent_len = (size_t)(last_slash - buf);
        for (size_t i = 0; i < cs->nrules; i++) {
            const cone_rule *cr = &cs->rules[i];
            if (cr->kind != CONE_RULE_NONE &&
                (cr->kind == CONE_RULE_PARENT ? cr->len == parent_len : cr->len <= parent_len) &&
                buf[cr->len] == '/' &&
                memcmp(buf, cr->dir, cr->len) == 0) {
                return true;
            }
        }
        return false;
    }
    int decision = sparse_last_match_exact(buf, false, rules, nrules);
    for (size_t pos = plen; decision == 0 && pos > 0; pos--) {
        if (buf[pos - 1] == '/') {
            buf[pos - 1] = '\0';
            decision = sparse_last_match_exact(buf, true, rules, nrules);
        }
    }
    return decision > 0;
}

static CLEFT_TREE_COLD bool sparse_load_rules(
    const uint8_t *raw,
    size_t len,
    bool cone,
    bool ignore_case,
    cleft_pattern_rule **rules_out,
    size_t *nrules_out,
    cone_ruleset *cs,
    char *scratch
) {
    bool has_empty_slash = false;
    *rules_out = NULL;
    *nrules_out = 0;
    (void)cleft_parse_pattern_rules(
        raw, len,
        CLEFT_RULE_SPARSE_MODE | (ignore_case ? CLEFT_RULE_IGNORE_CASE : 0u),
        rules_out, nrules_out, &has_empty_slash
    );
    memset(cs, 0, sizeof(*cs));
    return cone && build_cone_ruleset(*rules_out, *nrules_out, has_empty_slash, cs, scratch);
}

bool cleft_sparse_match_rules(const char *rules_text, size_t rules_len, bool cone, bool ignore_case, const char *path) {
    char *scratch = malloc(CLEFT_PATH_MAX);
    if (scratch == NULL) {
        return false;
    }
    cleft_pattern_rule *rules = NULL;
    size_t nrules = 0;
    cone_ruleset cs;
    bool use_cone = sparse_load_rules((const uint8_t *)rules_text, rules_len, cone, ignore_case, &rules, &nrules, &cs, scratch);
    bool keep = sparse_match_path(path, use_cone, &cs, rules, nrules, ignore_case, scratch);
    free_cone_ruleset(&cs);
    cleft_free_pattern_rules(rules, nrules);
    free(scratch);
    return keep;
}

static CLEFT_TREE_COLD int apply_sparse_checkout(const cleft_config *cfg, const char *src_git_dir, const char *common_dir, cleft_plan *plan, char *scratch) {
    if (!cfg->sparse_checkout) {
        return CLEFT_OK;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_joined_file(src_git_dir, "info/sparse-checkout", &raw, &len) != CLEFT_OK) {
        (void)cleft_read_joined_file(common_dir, "info/sparse-checkout", &raw, &len);
    }
    if (raw == NULL) {
        return CLEFT_OK;
    }
    cleft_pattern_rule *rules = NULL;
    size_t nrules = 0;
    cone_ruleset cs;
    bool use_cone = sparse_load_rules(raw, len, cfg->sparse_checkout_cone, cfg->ignore_case, &rules, &nrules, &cs, scratch);
    free(raw);
    if (!use_cone) {
        for (size_t r = 0; r < nrules; r++) {
            if (rules[r].pat[0] == '/' ||
                rules[r].pat[rules[r].pat_len - 1] == '/' ||
                cleft_has_complex_wildmatch(rules[r].pat, rules[r].pat_len, cfg->ignore_case)) {
                cleft_free_pattern_rules(rules, nrules);
                return CLEFT_ERR_FALLBACK;
            }
        }
    }
    for (size_t k = 0; k < plan->count; k++) {
        cleft_target_entry *te = &plan->entries[k];
        if (!sparse_match_path(te->path, use_cone, &cs, rules, nrules, cfg->ignore_case, scratch)) {
            te->action = CLEFT_ACT_SKIP_SPARSE;
        }
    }
    free_cone_ruleset(&cs);
    cleft_free_pattern_rules(rules, nrules);
    return CLEFT_OK;
}

static uint64_t fold_path_hash(const char *path, size_t len, bool *non_ascii_out) {
    uint64_t h = 14695981039346656037ULL;
    bool na = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)path[i];
        if (c >= 0x80u) {
            na = true;
        } else if (c >= 'A' && c <= 'Z') {
            c = (unsigned char)(c - 'A' + 'a');
        }
        h ^= (uint64_t)c;
        h *= 1099511628211ULL;
    }
    *non_ascii_out = na;
    return h;
}

static CLEFT_TREE_COLD void detect_case_collisions(cleft_plan *plan) {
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
    memset(table, 0xff, cap * sizeof(size_t));
    size_t mask = cap - 1;
    for (size_t i = 0; i < plan->count; i++) {
        cleft_target_entry *te = &plan->entries[i];
        if (te->action == CLEFT_ACT_SKIP_SPARSE) {
            continue;
        }
        bool na = false;
        size_t slot = (size_t)fold_path_hash(te->path, te->path_len, &na) & mask;
        if (na) {
            te->case_collision = true;
            plan->has_case_collisions = true;
        }
        for (;;) {
            if (table[slot] == SIZE_MAX) {
                table[slot] = i;
                break;
            }
            size_t prev_idx = table[slot];
            cleft_target_entry *pe = &plan->entries[prev_idx];
            if (pe->path_len == te->path_len && cleft_str_eq_ci_n(pe->path, pe->path_len, te->path)) {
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

static CLEFT_TREE_COLD unsigned attr_token_rules(const char *tok, size_t len, bool crlf_checkout) {
    if (len == 0 || tok[0] == '-' || tok[0] == '!') {
        return 0u;
    }
    static const char k_rules[] = "eol=lf\0filter=\0working-tree-encoding\0ident\0eol=\0text\0crlf";
    const char *p = k_rules;
    for (int i = 0; i < 7; i++) {
        size_t kl = strlen(p);
        bool len_ok = (i == 0 || i == 3) ? (len == kl)
            : (i < 5 ? len >= kl : (len == kl || (len > kl + 1 && tok[kl] == '=')));
        if (len_ok && memcmp(tok, p, kl) == 0) {
            if (i == 0) {
                return CLEFT_ATTR_RULE_TEXT_CLEAN;
            }
            return (i < 5 || crlf_checkout) ? CLEFT_ATTR_RULE_CHECKOUT : CLEFT_ATTR_RULE_TEXT_CLEAN;
        }
        p += kl + 1;
    }
    return 0u;
}

static bool is_attr_ws(uint8_t c) {
    return c == ' ' || c == '\t';
}

unsigned cleft_attr_blob_rules(const uint8_t *data, size_t len, bool crlf_checkout) {
    unsigned mask = 0u;
    size_t i = 0;
    const uint8_t *line_p = NULL;
    size_t l = 0;
    while (cleft_next_line(data, len, &i, &line_p, &l)) {
        const uint8_t *p = line_p;
        const uint8_t *end = p + l;
        while (p < end && is_attr_ws(*p)) {
            p++;
        }
        if (p == end || *p == '#') {
            continue;
        }
        if ((size_t)(end - p) >= 6 && memcmp(p, "[attr]", 6) == 0) {
            return mask | CLEFT_ATTR_RULE_CHECKOUT;
        }
        while (p < end && !is_attr_ws(*p)) {
            p += (*p == '\\' && p + 1 < end) ? 2 : 1;
        }
        while (p < end) {
            while (p < end && is_attr_ws(*p)) {
                p++;
            }
            const uint8_t *tstart = p;
            while (p < end && !is_attr_ws(*p)) {
                p++;
            }
            if (p > tstart) {
                mask |= attr_token_rules((const char *)tstart, (size_t)(p - tstart), crlf_checkout);
                if ((mask & CLEFT_ATTR_RULE_CHECKOUT) != 0u) {
                    return mask;
                }
            }
        }
    }
    return mask;
}

static CLEFT_TREE_COLD bool global_attributes_path(const cleft_config *cfg, const char *base_dir, char *out, size_t out_sz) {
    if (cfg->attributes_file[0] != '\0') {
        return cleft_resolve_tilde_path(cfg->attributes_file, base_dir, true, out, out_sz);
    }
    return cleft_xdg_git_path("attributes", out, out_sz);
}

static CLEFT_TREE_COLD __attribute__((noinline)) unsigned attr_file_rules(const char *path, bool reg_only) {
    struct stat st;
    if (reg_only && (stat(path, &st) != 0 || !S_ISREG(st.st_mode))) {
        return 0u;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(path, &raw, &len) != CLEFT_OK) {
        return 0u;
    }
    unsigned mask = cleft_attr_blob_rules(raw, len, false);
    free(raw);
    return mask;
}

static CLEFT_TREE_COLD unsigned attr_oid_rules(cleft_odb *odb, const cleft_oid *oid, bool crlf_checkout) {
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

static CLEFT_TREE_COLD int git_attr_nosystem_state(void) {
    const char *v = cleft_getenv_nonempty("GIT_ATTR_NOSYSTEM");
    return v == NULL ? 0 : cleft_parse_git_bool(v, true);
}

static CLEFT_TREE_COLD unsigned system_attr_rules(char *scratch) {
    if (git_attr_nosystem_state() > 0) {
        return 0u;
    }
    unsigned mask = attr_file_rules("/etc/gitattributes", true);
    const char *p = cleft_getenv_nonempty("PATH");
    char *dir_buf = scratch;
    char *cand = scratch + CLEFT_PATH_MAX;
    while (p != NULL && (mask & CLEFT_ATTR_RULE_CHECKOUT) == 0u) {
        const char *colon = strchr(p, ':');
        size_t elen = colon != NULL ? (size_t)(colon - p) : strlen(p);
        if (elen == 0) {
            dir_buf[0] = '.';
            dir_buf[1] = '\0';
        } else if (elen < CLEFT_PATH_MAX) {
            memcpy(dir_buf, p, elen);
            dir_buf[elen] = '\0';
        } else {
            dir_buf[0] = '\0';
        }
        struct stat st;
        if (dir_buf[0] != '\0' &&
            cleft_path_join(cand, CLEFT_PATH_MAX, dir_buf, "git") == CLEFT_OK &&
            stat(cand, &st) == 0 && S_ISREG(st.st_mode) && access(cand, X_OK) == 0) {
            for (int pass = 0; pass < 2 && (mask & CLEFT_ATTR_RULE_CHECKOUT) == 0u; pass++) {
                if (pass == 1 &&
                    (cleft_path_join(dir_buf, CLEFT_PATH_MAX, dir_buf, "git") != CLEFT_OK ||
                     cleft_path_realpath(dir_buf, cand, CLEFT_PATH_MAX) != CLEFT_OK ||
                     strcmp(cand, dir_buf) == 0 ||
                     cleft_path_dirname(cand, dir_buf, CLEFT_PATH_MAX) != CLEFT_OK)) {
                    break;
                }
                size_t len = cleft_path_trim_len(dir_buf);
                bool is_core = (len >= 17 && memcmp(dir_buf + len - 17, "/libexec/git-core", 17) == 0) ||
                               (len >= 13 && memcmp(dir_buf + len - 13, "/lib/git-core", 13) == 0);
                for (int i = 0; i <= (int)is_core && (mask & CLEFT_ATTR_RULE_CHECKOUT) == 0u; i++) {
                    const char *rel = "../../etc/gitattributes";
                    if (cleft_path_join(cand, CLEFT_PATH_MAX, dir_buf, i == 0 ? rel + 3 : rel) == CLEFT_OK) {
                        mask |= attr_file_rules(cand, true);
                    }
                }
            }
        }
        p = colon != NULL ? colon + 1 : NULL;
    }
    return mask;
}

static CLEFT_TREE_COLD unsigned repo_external_attr_rules(const cleft_config *cfg, const char *common_dir, const char *wt_dir, char *scratch) {
    if (cfg->autocrlf || cfg->eol_crlf) {
        return CLEFT_ATTR_RULE_CHECKOUT;
    }
    unsigned mask = system_attr_rules(scratch);
    if ((mask & CLEFT_ATTR_RULE_CHECKOUT) == 0u && global_attributes_path(cfg, wt_dir, scratch, CLEFT_PATH_MAX)) {
        mask |= attr_file_rules(scratch, false);
    }
    if ((mask & CLEFT_ATTR_RULE_CHECKOUT) == 0u &&
        common_dir != NULL && common_dir[0] != '\0' &&
        cleft_path_join(scratch, CLEFT_PATH_MAX, common_dir, "info/attributes") == CLEFT_OK) {
        mask |= attr_file_rules(scratch, false);
    }
    return mask;
}

static CLEFT_TREE_COLD unsigned index_attr_rules(cleft_odb *odb, const cleft_index *index, unsigned external_rules, bool crlf_checkout) {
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



static CLEFT_TREE_COLD void load_donor_config(
    const cleft_config *fallback_cfg,
    const char *common_dir,
    const cleft_donor_wt *donor,
    cleft_config *out_cfg,
    char *scratch
) {
    char *donor_git_dir = scratch;
    char *donor_branch = scratch + CLEFT_PATH_MAX;
    bool ok = false;
    if (common_dir != NULL && common_dir[0] != '\0' &&
        donor->index_path[0] != '\0' &&
        cleft_path_dirname(donor->index_path, donor_git_dir, CLEFT_PATH_MAX) == CLEFT_OK) {
        const char *branch_arg = cleft_read_head_symref(donor_git_dir, donor_branch, CLEFT_PATH_MAX, NULL, 0) ? donor_branch : NULL;
        ok = cleft_config_load_ex(donor_git_dir, common_dir, donor->root_dir, branch_arg, out_cfg, NULL) == CLEFT_OK;
    }
    if (!ok) {
        *out_cfg = *fallback_cfg;
    }
}

static CLEFT_TREE_COLD bool attr_config_requires_fallback(const cleft_config *cfg) {
    return cleft_getenv_nonempty("GIT_ATTR_SOURCE") != NULL ||
           git_attr_nosystem_state() < 0 ||
           (cfg->attributes_file[0] != '\0' && !cleft_path_is_abs_or_tilde(cfg->attributes_file));
}

static CLEFT_TREE_COLD int apply_gitattributes(
    const cleft_config *cfg,
    cleft_odb *odb,
    const char *common_dir,
    const char *src_wt_dir,
    const cleft_oid *target_commit_oid,
    cleft_plan *plan,
    char *scratch
) {
    bool crlf_checkout = cfg->autocrlf || cfg->eol_crlf;
    unsigned rules = repo_external_attr_rules(cfg, common_dir, src_wt_dir, scratch);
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
    for (size_t i = 0; i < plan->count; i++) {
        const cleft_target_entry *te = &plan->entries[i];
        if (te->action == CLEFT_ACT_SKIP_SPARSE || (te->mode != 0100644u && te->mode != 0100755u)) {
            continue;
        }
        if (cleft_buf_append(&stdin_paths, te->path, te->path_len + 1) != CLEFT_OK) {
            cleft_buf_free(&stdin_paths);
            return CLEFT_ERR_NOMEM;
        }
    }
    if (stdin_paths.len == 0) {
        cleft_buf_free(&stdin_paths);
        return CLEFT_OK;
    }

    char *attr_cfg_arg = scratch + CLEFT_PATH_MAX;
    char *commit_hex = attr_cfg_arg + CLEFT_PATH_MAX + 32;
    cleft_oid_to_hex(target_commit_oid, commit_hex);

    const char *af = NULL;
    bool have_global = global_attributes_path(cfg, src_wt_dir, scratch, CLEFT_PATH_MAX);
    if (cfg->attributes_file[0] != '\0') {
        if (have_global) {
            if (scratch[0] != '/') {
                (void)cleft_path_make_abs(scratch, scratch, CLEFT_PATH_MAX);
            }
            af = scratch;
        }
    } else {
        struct stat ast;
        af = (have_global && stat(scratch, &ast) == 0) ? scratch : "/dev/null";
    }
    if (af != NULL) {
        snprintf(attr_cfg_arg, CLEFT_PATH_MAX + 32, "core.attributesFile=%s", af);
    }
    const char *argv_all[] = {
        "-c", attr_cfg_arg,
        "-c", cfg->ignore_case ? "core.ignoreCase=true" : "core.ignoreCase=false",
        "check-attr", "--source", commit_hex, "-z", "--stdin",
        "filter", "ident", "working-tree-encoding", "eol", "text", "crlf", NULL
    };
    const char *const *argv_src = af != NULL ? argv_all : argv_all + 2;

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
    const char *cur_path = NULL;

    for (;;) {
        const char *tok[3];
        int got = 0;
        while (got < 3 && pos < out.len) {
            tok[got++] = out.data + pos;
            pos += strlen(out.data + pos) + 1;
        }
        if (got < 3 || cur_path == NULL || strcmp(cur_path, tok[0]) != 0) {
            if (cur_path != NULL && (cur_needs_conv || (crlf_checkout && !cur_text_unset))) {
                plan->entries[cur_idx].action = CLEFT_ACT_ATTR_CHECKOUT;
                plan->attr_checkout_count++;
            }
            if (got < 3) {
                break;
            }
            cur_path = tok[0];
            cur_needs_conv = false;
            cur_text_unset = false;
            while (cur_idx < plan->count && strcmp(plan->entries[cur_idx].path, cur_path) != 0) {
                cur_idx++;
            }
            if (cur_idx >= plan->count) {
                break;
            }
        }
        int ai = cleft_str_index(tok[1], argv_all + 9, 6, false);
        const char *val = tok[2];
        if (strcmp(val, "unset") == 0) {
            if (ai >= 4) {
                cur_text_unset = true;
            }
        } else if (strcmp(val, "unspecified") != 0 &&
                   (ai == 0 || ai == 2 ||
                    (ai == 1 && strcmp(val, "set") == 0) ||
                    (ai == 3 && strcmp(val, "crlf") == 0) ||
                    (ai == 4 && crlf_checkout))) {
            cur_needs_conv = true;
        }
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
    char *scratch = malloc(CLEFT_PATH_MAX * 2u + 128u);
    if (scratch == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    scratch[0] = '\0';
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
        scratch,
        0,
        plan
    );
    if (rc != CLEFT_OK) {
        goto fail;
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

    rc = apply_sparse_checkout(cfg, src_git_dir, common_dir, plan, scratch);
    if (rc != CLEFT_OK) {
        goto fail;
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
        rc = oid_map_init(&omap, total_donor_entries);
        if (rc != CLEFT_OK) {
            goto fail;
        }
        cleft_config *donor_cfg = malloc(sizeof(*donor_cfg));
        if (donor_cfg == NULL) {
            free(omap.slots);
            rc = CLEFT_ERR_NOMEM;
            goto fail;
        }
        for (size_t d = 0; d < donor_count; d++) {
            if (!donors[d].loaded) {
                continue;
            }
            const cleft_index *didx = &donors[d].index;
            load_donor_config(cfg, common_dir, &donors[d], donor_cfg, scratch);
            unsigned donor_ext = repo_external_attr_rules(donor_cfg, common_dir, donors[d].root_dir, scratch);
            if ((index_attr_rules(odb, didx, donor_ext, donor_cfg->autocrlf || donor_cfg->eol_crlf) & CLEFT_ATTR_RULE_CHECKOUT) != 0u) {
                continue;
            }
            if (d == 0) {
                path_donor = didx;
            }
            for (size_t i = 0; i < didx->count; i++) {
                const cleft_index_entry *e = &didx->entries[i];
                if ((e->mode == 0100644u || e->mode == 0100755u) &&
                    cleft_index_entry_is_certifiable(e, &didx->index_mtime)) {
                    oid_map_slot *s = oid_map_slot_for(&omap, &e->oid);
                    if (s->entry == NULL) {
                        s->donor_wt_idx = (uint16_t)d;
                        s->entry = e;
                    }
                }
            }
        }
        free(donor_cfg);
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
        te->action = CLEFT_ACT_MATERIALIZE;
        const cleft_index_entry *cand = path_donor != NULL
            ? match_sorted_path(path_donor, &path_cursor, te->path, te->path_len) : NULL;
        if (cand != NULL &&
            ((cand->mode != 0100644u && cand->mode != 0100755u) ||
             !cleft_oid_eq(&cand->oid, &te->oid) ||
             !cleft_index_entry_is_certifiable(cand, &src_idx->index_mtime))) {
            cand = NULL;
        }
        bool have_sz = false;
        bool sz_ok = false;
        uint64_t blob_sz = 0;
        for (int pass = 0; pass < 2; pass++) {
            uint16_t wt_idx = 0;
            if (pass == 1) {
                const oid_map_slot *slot = omap.slots != NULL ? oid_map_slot_for(&omap, &te->oid) : NULL;
                cand = slot != NULL ? slot->entry : NULL;
                if (cand != NULL) {
                    wt_idx = slot->donor_wt_idx;
                }
            }
            if (cand != NULL) {
                if (!have_sz) {
                    have_sz = true;
                    sz_ok = cleft_odb_blob_size(odb, &te->oid, &blob_sz) == CLEFT_OK;
                }
                if (sz_ok && blob_sz == (uint64_t)cand->file_size) {
                    te->action = pass == 0 ? CLEFT_ACT_CLONE_PATH : CLEFT_ACT_CLONE_OID;
                    te->donor_wt_idx = wt_idx;
                    te->donor_entry = cand;
                    break;
                }
            }
        }
    }

    free(omap.slots);

    if (cfg->ignore_case) {
        detect_case_collisions(plan);
    }

    rc = apply_gitattributes(cfg, odb, common_dir, src_wt_dir, target_commit_oid, plan, scratch);
fail:
    free(scratch);
    if (rc != CLEFT_OK) {
        cleft_plan_free(plan);
    }
    return rc;
}

void cleft_plan_free(cleft_plan *plan) {
    free(plan->entries);
    cleft_arena_free(&plan->arena);
    memset(plan, 0, sizeof(*plan));
}
