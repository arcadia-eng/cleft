#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "odb.h"
#include "inflate.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__clang__)
#define CLEFT_ODB_COLD __attribute__((cold, minsize))
#elif defined(__GNUC__)
#define CLEFT_ODB_COLD __attribute__((cold))
#else
#define CLEFT_ODB_COLD
#endif

static CLEFT_ODB_COLD void odb_strvec_free(char **items, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(items[i]);
    }
    free(items);
}

static CLEFT_ODB_COLD int odb_strvec_push(char ***items, size_t *count, size_t *cap, const char *s, size_t init_cap) {
    if (!cleft_vec_grow((void **)items, cap, *count + 1, sizeof(char *), init_cap)) {
        return CLEFT_ERR_NOMEM;
    }
    char *copy = strdup(s);
    if (copy == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    (*items)[(*count)++] = copy;
    return CLEFT_OK;
}

static CLEFT_ODB_COLD size_t find_pack_by_idx_path(const cleft_odb *odb, const char *idx_path) {
    for (size_t i = 0; i < odb->pack_count; i++) {
        if (strcmp(odb->packs[i].idx_path, idx_path) == 0) {
            return i;
        }
    }
    return SIZE_MAX;
}

static CLEFT_ODB_COLD int add_pack_from_dir(cleft_odb *odb, const char *pack_dir, const char *idx_name) {
    size_t name_len = strlen(idx_name);
    if (name_len < 5 || strcmp(idx_name + name_len - 4, ".idx") != 0) {
        return CLEFT_OK;
    }
    cleft_pack *cand = calloc(1, sizeof(*cand));
    if (cand == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    int rc = CLEFT_OK;
    if (cleft_path_join(cand->idx_path, sizeof(cand->idx_path), pack_dir, idx_name) != CLEFT_OK ||
        find_pack_by_idx_path(odb, cand->idx_path) != SIZE_MAX) {
        goto done;
    }
    size_t ilen = strlen(cand->idx_path);
    if (ilen + 2 > sizeof(cand->pack_path)) {
        goto done;
    }
    memcpy(cand->pack_path, cand->idx_path, ilen - 4);
    memcpy(cand->pack_path + ilen - 4, ".pack", 6);
    if (cleft_mmap_readonly(cand->idx_path, 1, &cand->idx_map, &cand->idx_len, NULL) != CLEFT_OK) {
        goto done;
    }
    rc = CLEFT_ERR_UNSUPPORTED;
    if (cand->idx_len >= 8 + 256 * 4 && cleft_get_be32(cand->idx_map) == 0xff744f63u) {
        if (cleft_get_be32(cand->idx_map + 4) != 2u) {
            goto fail;
        }
        cand->idx_version = 2;
        cand->obj_count = cleft_get_be32(cand->idx_map + 8 + 255 * 4);
    } else if (odb->hash_alg == CLEFT_HASH_SHA1 && cand->idx_len >= 256u * 4u + 40u) {
        uint32_t prev = 0;
        for (size_t i = 0; i < 256; i++) {
            uint32_t cur = cleft_get_be32(cand->idx_map + i * 4);
            if (cur < prev) {
                goto fail;
            }
            prev = cur;
        }
        if (cand->idx_len != 256u * 4u + (size_t)prev * 24u + 40u) {
            goto fail;
        }
        cand->idx_version = 1;
        cand->obj_count = prev;
    } else {
        goto fail;
    }
    rc = CLEFT_OK;
    if (cleft_mmap_readonly(cand->pack_path, 12, &cand->pack_map, &cand->pack_len, NULL) != CLEFT_OK ||
        cleft_get_be32(cand->pack_map) != 0x5041434bu) {
        goto fail;
    }
    if (!cleft_vec_grow((void **)&odb->packs, &odb->pack_cap, odb->pack_count + 1, sizeof(cleft_pack), 16)) {
        rc = CLEFT_ERR_NOMEM;
        goto fail;
    }
    odb->packs[odb->pack_count++] = *cand;
    free(cand);
    return CLEFT_OK;
fail:
    if (cand->pack_map != NULL) {
        munmap(cand->pack_map, cand->pack_len);
    }
    munmap(cand->idx_map, cand->idx_len);
done:
    free(cand);
    return rc;
}

static CLEFT_ODB_COLD int scan_pack_dir(cleft_odb *odb, const char *obj_dir) {
    char *pack_dir = cleft_path_join_alloc(obj_dir, "pack");
    DIR *d = pack_dir != NULL ? opendir(pack_dir) : NULL;
    int rc = CLEFT_OK;
    if (d != NULL) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            size_t len = strlen(ent->d_name);
            if (len > 9 && strcmp(ent->d_name + len - 9, ".promisor") == 0) {
                odb->has_promisor_pack = true;
            }
            rc = add_pack_from_dir(odb, pack_dir, ent->d_name);
            if (rc != CLEFT_OK) {
                break;
            }
        }
        closedir(d);
    }
    free(pack_dir);
    return rc;
}

static CLEFT_ODB_COLD void load_midx(cleft_odb *odb, const char *obj_dir) {
    char *path_buf = cleft_path_join_alloc(obj_dir, "pack/multi-pack-index");
    uint8_t *map = NULL;
    size_t len = 0;
    if (path_buf == NULL || cleft_mmap_readonly(path_buf, 12, &map, &len, NULL) != CLEFT_OK) {
        free(path_buf);
        return;
    }
    cleft_midx *mx = NULL;
    uint8_t want_ver = odb->hash_alg == CLEFT_HASH_SHA256 ? 2 : 1;
    uint8_t chunk_count = map[6];
    if (cleft_get_be32(map) != 0x4d494458u || map[4] != 1 ||
        map[5] != want_ver || 12u + ((size_t)chunk_count + 1u) * 12u > len) {
        goto fail;
    }
    mx = calloc(1, sizeof(*mx));
    if (mx == NULL) {
        goto fail;
    }
    mx->map = map;
    mx->len = len;
    mx->pack_count = cleft_get_be32(map + 8);
    const uint8_t *pnam = NULL;
    size_t pnam_len = 0;
    for (uint8_t i = 0; i < chunk_count; i++) {
        const uint8_t *ce = map + 12 + (size_t)i * 12;
        uint64_t off = cleft_get_be64(ce + 4);
        uint64_t next_off = cleft_get_be64(ce + 16);
        if (off > len || next_off > len || next_off < off) {
            goto fail;
        }
        size_t clen = (size_t)(next_off - off);
        uint32_t tag = cleft_get_be32(ce);
        if (tag == 0x504e414du) {
            pnam = map + off;
            pnam_len = clen;
        } else if (tag == 0x4f494446u && clen == 256 * 4) {
            mx->oidf = map + off;
        } else if (tag == 0x4f49444cu) {
            mx->oidl = map + off;
        } else if (tag == 0x4f4f4646u) {
            mx->ooff = map + off;
        } else if (tag == 0x4c4f4646u) {
            mx->loff = map + off;
            mx->loff_len = clen;
        }
    }
    if (pnam == NULL || mx->oidf == NULL || mx->oidl == NULL || mx->ooff == NULL) {
        goto fail;
    }
    mx->obj_count = cleft_get_be32(mx->oidf + 255 * 4);
    mx->pack_map_idx = malloc((size_t)mx->pack_count * sizeof(size_t));
    if (mx->pack_map_idx == NULL) {
        goto fail;
    }
    char *base = strrchr(path_buf, '/') + 1;
    size_t rem_sz = CLEFT_PATH_MAX - (size_t)(base - path_buf);
    size_t pos = 0;
    for (uint32_t pi = 0; pi < mx->pack_count; pi++) {
        if (pos >= pnam_len) {
            goto fail;
        }
        const char *idx_name = (const char *)(pnam + pos);
        pos += strnlen(idx_name, pnam_len - pos) + 1;
        cleft_copy_cstr(base, rem_sz, idx_name);
        size_t found = find_pack_by_idx_path(odb, path_buf);
        if (found == SIZE_MAX) {
            goto fail;
        }
        mx->pack_map_idx[pi] = found;
    }
    odb->midx = mx;
    free(path_buf);
    return;
fail:
    if (mx != NULL) {
        free(mx->pack_map_idx);
        free(mx);
    }
    munmap(map, len);
    free(path_buf);
}

static CLEFT_ODB_COLD void free_midx(cleft_odb *odb) {
    if (odb->midx != NULL) {
        munmap(odb->midx->map, odb->midx->len);
        free(odb->midx->pack_map_idx);
        free(odb->midx);
        odb->midx = NULL;
    }
}

static CLEFT_ODB_COLD bool dir_has_any_file(const char *dir_path, int depth) {
    if (depth >= 32) {
        return true;
    }
    DIR *d = opendir(dir_path);
    if (d == NULL) {
        return false;
    }
    struct dirent *ent;
    bool found = false;
    while ((ent = readdir(d)) != NULL) {
        if (cleft_is_dot_dir(ent->d_name)) {
            continue;
        }
        char *child = cleft_path_join_alloc(dir_path, ent->d_name);
        struct stat st;
        found = child == NULL || stat(child, &st) != 0 || !S_ISDIR(st.st_mode) || dir_has_any_file(child, depth + 1);
        free(child);
        if (found) {
            break;
        }
    }
    closedir(d);
    return found;
}

static CLEFT_ODB_COLD bool has_replace_refs(const char *common_dir) {
    if (getenv("GIT_NO_REPLACE_OBJECTS") != NULL) {
        return false;
    }
    if (getenv("GIT_REPLACE_REF_BASE") != NULL) {
        return true;
    }
    char *rep_dir = cleft_path_join_alloc(common_dir, "refs/replace");
    bool has = rep_dir == NULL || dir_has_any_file(rep_dir, 0);
    free(rep_dir);
    if (has) {
        return true;
    }
    return cleft_scan_packed_refs(common_dir, "refs/replace/", 2, 0, NULL) != CLEFT_ERR_NOTFOUND;
}

static CLEFT_ODB_COLD bool parse_alt_entry(const char *src, size_t len, bool colon_sep, const char **next_out, char *out, size_t out_sz) {
    size_t pos = 0;
    size_t opos = 0;
    if (len == 0 || src[0] != '"') {
        while (pos < len && (!colon_sep || src[pos] != ':')) {
            pos++;
        }
        if (pos >= out_sz) {
            return false;
        }
        memcpy(out, src, pos);
        opos = pos;
        goto done;
    }
    pos = 1;
    while (pos < len) {
        char c = src[pos++];
        if (c == '"') {
            if (opos >= out_sz || (colon_sep && pos < len && src[pos] != ':')) {
                return false;
            }
            goto done;
        }
        char emit = c;
        if (c == '\\') {
            if (pos >= len) {
                return false;
            }
            char e = src[pos++];
            if (e >= '0' && e <= '7') {
                unsigned v = (unsigned)(e - '0');
                for (int k = 0; k < 2 && pos < len && src[pos] >= '0' && src[pos] <= '7'; k++) {
                    v = (v << 3) | (unsigned)(src[pos++] - '0');
                }
                emit = (char)(v & 0xffu);
            } else {
                static const char k_ef[] = "abfnrtv\\\"";
                static const char k_et[] = "\a\b\f\n\r\t\v\\\"";
                const char *hit = strchr(k_ef, (int)e);
                emit = hit != NULL ? k_et[hit - k_ef] : e;
            }
        }
        if (opos + 1 >= out_sz) {
            return false;
        }
        out[opos++] = emit;
    }
    return false;
done:
    out[opos] = '\0';
    if (next_out != NULL) {
        *next_out = src + pos + (colon_sep && pos < len && src[pos] == ':' ? 1 : 0);
    }
    return true;
}

typedef struct {
    char **items;
    size_t count;
    size_t cap;
    char *tmp;
} alt_visited;

static CLEFT_ODB_COLD int load_alternates_rec(cleft_odb *odb, const char *obj_dir, int depth, alt_visited *vis);

static CLEFT_ODB_COLD int register_alternate_dir(cleft_odb *odb, const char *resolved, int depth, alt_visited *vis) {
    const char *key = cleft_path_realpath(resolved, vis->tmp, CLEFT_PATH_MAX) == CLEFT_OK ? vis->tmp : resolved;
    for (size_t i = 0; i < vis->count; i++) {
        if (strcmp(vis->items[i], key) == 0) {
            return CLEFT_OK;
        }
    }
    int rc = odb_strvec_push(&vis->items, &vis->count, &vis->cap, key, 16);
    if (rc == CLEFT_OK) {
        rc = odb_strvec_push(&odb->alt_dirs, &odb->alt_count, &odb->alt_cap, key, 8);
    }
    if (rc == CLEFT_OK) {
        const char *owned = vis->items[vis->count - 1];
        rc = scan_pack_dir(odb, owned);
        if (rc == CLEFT_OK) {
            rc = load_alternates_rec(odb, owned, depth + 1, vis);
        }
    }
    return rc;
}

static CLEFT_ODB_COLD int load_alternates_rec(cleft_odb *odb, const char *obj_dir, int depth, alt_visited *vis) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (depth >= 5 || cleft_read_joined_file(obj_dir, "info/alternates", &raw, &len) != CLEFT_OK) {
        return CLEFT_OK;
    }
    int rc = CLEFT_OK;
    size_t i = 0;
    const uint8_t *lp = NULL;
    size_t l = 0;
    while (rc == CLEFT_OK && cleft_next_line(raw, len, &i, &lp, &l)) {
        if (l == 0 || lp[0] == '#' || !parse_alt_entry((const char *)lp, l, false, NULL, vis->tmp, CLEFT_PATH_MAX) || vis->tmp[0] == '\0') {
            continue;
        }
        if (cleft_path_join_rel(obj_dir, vis->tmp, vis->tmp + CLEFT_PATH_MAX, CLEFT_PATH_MAX)) {
            rc = register_alternate_dir(odb, vis->tmp + CLEFT_PATH_MAX, depth, vis);
        }
    }
    free(raw);
    return rc;
}

static CLEFT_ODB_COLD int load_env_alternates(cleft_odb *odb, alt_visited *vis) {
    const char *p = cleft_getenv_nonempty("GIT_ALTERNATE_OBJECT_DIRECTORIES");
    if (p == NULL) {
        return CLEFT_OK;
    }
    int rc = CLEFT_OK;
    char *entry = vis->tmp + CLEFT_PATH_MAX;
    while (*p != '\0' && rc == CLEFT_OK) {
        if (!parse_alt_entry(p, strlen(p), true, &p, entry, CLEFT_PATH_MAX)) {
            return CLEFT_ERR_UNSUPPORTED;
        }
        if (entry[0] == '\0') {
            continue;
        }
        rc = entry[0] != '/' ? CLEFT_ERR_UNSUPPORTED : register_alternate_dir(odb, entry, 0, vis);
    }
    return rc;
}

static CLEFT_ODB_COLD int load_alternates(cleft_odb *odb) {
    alt_visited vis = {0};
    vis.tmp = malloc(CLEFT_PATH_MAX * 2u);
    if (vis.tmp == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    const char *root_key = cleft_path_realpath(odb->objects_dir, vis.tmp, CLEFT_PATH_MAX) == CLEFT_OK ? vis.tmp : odb->objects_dir;
    int rc = odb_strvec_push(&vis.items, &vis.count, &vis.cap, root_key, 16);
    if (rc == CLEFT_OK) {
        rc = load_env_alternates(odb, &vis);
    }
    if (rc == CLEFT_OK) {
        rc = load_alternates_rec(odb, odb->objects_dir, 0, &vis);
    }
    free(vis.tmp);
    odb_strvec_free(vis.items, vis.count);
    return rc;
}

CLEFT_ODB_COLD __attribute__((noinline)) int cleft_odb_open(cleft_odb *odb, const char *common_dir, cleft_hash_alg alg) {
    memset(odb, 0, sizeof(*odb));
    odb->hash_alg = alg;
    if (has_replace_refs(common_dir)) {
        return CLEFT_ERR_UNSUPPORTED;
    }
    const char *env_obj_dir = getenv("GIT_OBJECT_DIRECTORY");
    if (env_obj_dir != NULL) {
        if (env_obj_dir[0] != '/') {
            return CLEFT_ERR_UNSUPPORTED;
        }
        size_t olen = strlen(env_obj_dir);
        if (olen >= sizeof(odb->objects_dir)) {
            return CLEFT_ERR_FORMAT;
        }
        memcpy(odb->objects_dir, env_obj_dir, olen + 1);
    } else if (cleft_path_join(odb->objects_dir, sizeof(odb->objects_dir), common_dir, "objects") != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    if (pthread_mutex_init(&odb->cache_mu, NULL) != 0) {
        return CLEFT_ERR_GENERIC;
    }
    if (pthread_rwlock_init(&odb->packs_lock, NULL) != 0) {
        pthread_mutex_destroy(&odb->cache_mu);
        return CLEFT_ERR_GENERIC;
    }
    int rc = scan_pack_dir(odb, odb->objects_dir);
    if (rc == CLEFT_OK) {
        load_midx(odb, odb->objects_dir);
        rc = load_alternates(odb);
    }
    if (rc != CLEFT_OK) {
        cleft_odb_close(odb);
    }
    return rc;
}

CLEFT_ODB_COLD void cleft_odb_close(cleft_odb *odb) {
    odb_strvec_free(odb->alt_dirs, odb->alt_count);
    for (size_t i = 0; i < odb->pack_count; i++) {
        if (odb->packs[i].idx_map != NULL) {
            munmap(odb->packs[i].idx_map, odb->packs[i].idx_len);
        }
        if (odb->packs[i].pack_map != NULL) {
            munmap(odb->packs[i].pack_map, odb->packs[i].pack_len);
        }
    }
    free(odb->packs);
    free_midx(odb);
    for (size_t i = 0; i < CLEFT_DELTA_CACHE_SLOTS; i++) {
        free(odb->cache[i].data);
    }
    pthread_rwlock_destroy(&odb->packs_lock);
    pthread_mutex_destroy(&odb->cache_mu);
    memset(odb, 0, sizeof(*odb));
}

static bool fanout_bsearch(const uint8_t *fanout, const uint8_t *table, size_t stride, size_t oid_off, const cleft_oid *oid, uint32_t *idx_out) {
    uint8_t first = oid->bytes[0];
    uint32_t lo = first == 0 ? 0 : cleft_get_be32(fanout + ((size_t)first - 1) * 4);
    uint32_t hi = cleft_get_be32(fanout + (size_t)first * 4);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        int cmp = memcmp(table + (size_t)mid * stride + oid_off, oid->bytes, oid->len);
        if (cmp == 0) {
            *idx_out = mid;
            return true;
        }
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return false;
}

static bool decode_pack_off(uint32_t off32, const uint8_t *off64, size_t off64_len, uint64_t *offset_out) {
    if ((off32 & 0x80000000u) == 0u) {
        *offset_out = (uint64_t)off32;
        return true;
    }
    uint32_t lidx = off32 & 0x7fffffffu;
    if (off64 == NULL || ((size_t)lidx + 1) * 8 > off64_len) {
        return false;
    }
    *offset_out = cleft_get_be64(off64 + (size_t)lidx * 8);
    return true;
}

static bool lookup_in_idx(const cleft_pack *p, const cleft_oid *oid, uint64_t *offset_out) {
    size_t rawsz = oid->len;
    uint32_t mid = 0;
    if (p->idx_version == 1) {
        if (rawsz != CLEFT_OID_SHA1_RAWSZ ||
            !fanout_bsearch(p->idx_map, p->idx_map + 256 * 4, 24, 4, oid, &mid)) {
            return false;
        }
        *offset_out = (uint64_t)cleft_get_be32(p->idx_map + 256 * 4 + (size_t)mid * 24);
        return true;
    }
    const uint8_t *oids = p->idx_map + 8 + 256 * 4;
    if (!fanout_bsearch(p->idx_map + 8, oids, rawsz, 0, oid, &mid)) {
        return false;
    }
    const uint8_t *off32 = oids + (size_t)p->obj_count * (rawsz + 4);
    const uint8_t *off64 = off32 + (size_t)p->obj_count * 4;
    size_t off64_base = (size_t)(off64 - p->idx_map);
    size_t off64_len = off64_base <= p->idx_len ? p->idx_len - off64_base : 0;
    return decode_pack_off(cleft_get_be32(off32 + (size_t)mid * 4), off64, off64_len, offset_out);
}

static bool lookup_in_midx(const cleft_odb *odb, const cleft_oid *oid, size_t *pack_idx_out, uint64_t *offset_out) {
    const cleft_midx *mx = odb->midx;
    uint32_t mid = 0;
    if (mx == NULL || !fanout_bsearch(mx->oidf, mx->oidl, oid->len, 0, oid, &mid)) {
        return false;
    }
    const uint8_t *ent = mx->ooff + (size_t)mid * 8;
    uint32_t pid = cleft_get_be32(ent);
    if (pid >= mx->pack_count) {
        return false;
    }
    *pack_idx_out = mx->pack_map_idx[pid];
    return decode_pack_off(cleft_get_be32(ent + 4), mx->loff, mx->loff_len, offset_out);
}

static bool cache_get(cleft_odb *odb, uint32_t pack_idx, uint64_t offset, cleft_obj_type *type_out, uint8_t **data_out, size_t *len_out) {
    pthread_mutex_lock(&odb->cache_mu);
    bool hit = false;
    for (size_t i = 0; i < CLEFT_DELTA_CACHE_SLOTS; i++) {
        cleft_delta_cache_entry *e = &odb->cache[i];
        if (e->data != NULL && e->pack_idx == pack_idx && e->offset == offset) {
            uint8_t *copy = (uint8_t *)cleft_strdup_n((const char *)e->data, e->len);
            if (copy != NULL) {
                e->stamp = ++odb->cache_clock;
                *type_out = e->type;
                *data_out = copy;
                *len_out = e->len;
                hit = true;
            }
            break;
        }
    }
    pthread_mutex_unlock(&odb->cache_mu);
    return hit;
}

static void cache_put(cleft_odb *odb, uint32_t pack_idx, uint64_t offset, cleft_obj_type type, const uint8_t *data, size_t len) {
    if (len > 512u * 1024u) {
        return;
    }
    pthread_mutex_lock(&odb->cache_mu);
    size_t victim = SIZE_MAX;
    for (size_t i = 0; i < CLEFT_DELTA_CACHE_SLOTS; i++) {
        cleft_delta_cache_entry *e = &odb->cache[i];
        if (e->data == NULL) {
            victim = i;
        } else if (e->pack_idx == pack_idx && e->offset == offset) {
            e->stamp = ++odb->cache_clock;
            goto done;
        }
    }
    while (victim == SIZE_MAX || odb->cache_bytes + len > CLEFT_DELTA_CACHE_MAX_BYTES) {
        size_t ev = SIZE_MAX;
        for (size_t i = 0; i < CLEFT_DELTA_CACHE_SLOTS; i++) {
            if (odb->cache[i].data != NULL && (ev == SIZE_MAX || odb->cache[i].stamp < odb->cache[ev].stamp)) {
                ev = i;
            }
        }
        if (ev == SIZE_MAX) {
            goto done;
        }
        odb->cache_bytes -= odb->cache[ev].len;
        free(odb->cache[ev].data);
        odb->cache[ev].data = NULL;
        odb->cache[ev].len = 0;
        victim = ev;
    }
    uint8_t *copy = (uint8_t *)cleft_strdup_n((const char *)data, len);
    if (copy != NULL) {
        odb->cache[victim] = (cleft_delta_cache_entry){pack_idx, offset, type, copy, len, ++odb->cache_clock};
        odb->cache_bytes += len;
    }
done:
    pthread_mutex_unlock(&odb->cache_mu);
}

static int decode_delta_size_u64(const uint8_t *delta, size_t dlen, size_t *pos, uint64_t *out_sz) {
    uint64_t sz = 0;
    unsigned shift = 0;
    while (*pos < dlen) {
        uint8_t b = delta[(*pos)++];
        if (shift >= 64 || (shift == 63 && (b & 0x7eu) != 0u)) {
            return CLEFT_ERR_FORMAT;
        }
        sz |= (uint64_t)(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0u) {
            *out_sz = sz;
            return CLEFT_OK;
        }
        shift += 7;
    }
    return CLEFT_ERR_FORMAT;
}

static int decode_delta_hdr(const uint8_t *d, size_t dlen, size_t *pos, uint64_t *base_sz, uint64_t *res_sz) {
    return decode_delta_size_u64(d, dlen, pos, base_sz) == CLEFT_OK &&
           decode_delta_size_u64(d, dlen, pos, res_sz) == CLEFT_OK ? CLEFT_OK : CLEFT_ERR_FORMAT;
}

static int apply_delta(const uint8_t *base, size_t base_len, const uint8_t *delta, size_t delta_len, uint8_t **out_buf, size_t *out_len) {
    size_t pos = 0;
    uint64_t expect_base = 0;
    uint64_t result_len_u64 = 0;
    if (decode_delta_hdr(delta, delta_len, &pos, &expect_base, &result_len_u64) != CLEFT_OK ||
        expect_base != (uint64_t)base_len ||
        result_len_u64 > (uint64_t)SIZE_MAX) {
        return CLEFT_ERR_FORMAT;
    }
    size_t result_len = (size_t)result_len_u64;
    uint8_t *out = malloc(result_len + 1);
    if (out == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    size_t out_pos = 0;
    while (pos < delta_len) {
        uint8_t cmd = delta[pos++];
        if ((cmd & 0x80u) != 0u) {
            uint64_t cp_off = 0;
            uint64_t cp_size = 0;
            for (unsigned b = 0; b < 7; b++) {
                if ((cmd & (1u << b)) != 0u) {
                    if (pos >= delta_len) {
                        goto bad;
                    }
                    uint64_t v = (uint64_t)delta[pos++] << ((b & 3u) * 8u);
                    if (b < 4) {
                        cp_off |= v;
                    } else {
                        cp_size |= v;
                    }
                }
            }
            if (cp_size == 0) {
                cp_size = 0x10000u;
            }
            if (cp_off + cp_size > base_len || out_pos + cp_size > result_len) {
                goto bad;
            }
            memcpy(out + out_pos, base + cp_off, (size_t)cp_size);
            out_pos += (size_t)cp_size;
        } else if (cmd != 0) {
            if (pos + cmd > delta_len || out_pos + cmd > result_len) {
                goto bad;
            }
            memcpy(out + out_pos, delta + pos, cmd);
            pos += cmd;
            out_pos += cmd;
        } else {
            goto bad;
        }
    }
    if (out_pos != result_len) {
        goto bad;
    }
    out[result_len] = 0;
    *out_buf = out;
    *out_len = result_len;
    return CLEFT_OK;
bad:
    free(out);
    return CLEFT_ERR_FORMAT;
}

static int parse_pack_entry_hdr(const cleft_pack *p, uint64_t offset, cleft_obj_type *type_out, uint64_t *size_out, size_t *pos_out) {
    if (offset >= p->pack_len) {
        return CLEFT_ERR_FORMAT;
    }
    size_t pos = (size_t)offset;
    uint8_t b = p->pack_map[pos++];
    cleft_obj_type otype = (cleft_obj_type)((b >> 4) & 7u);
    uint64_t size = (uint64_t)(b & 0x0fu);
    unsigned shift = 4;
    while ((b & 0x80u) != 0u) {
        if (pos >= p->pack_len || shift >= 63) {
            return CLEFT_ERR_FORMAT;
        }
        b = p->pack_map[pos++];
        size |= (uint64_t)(b & 0x7fu) << shift;
        shift += 7;
    }
    *type_out = otype;
    *size_out = size;
    *pos_out = pos;
    return CLEFT_OK;
}

static int read_by_oid(cleft_odb *odb, const cleft_oid *oid, int depth, cleft_obj_type *type_out, uint8_t **data_out, size_t *len_out);

static int parse_pack_delta_base(
    const cleft_pack *p,
    cleft_hash_alg alg,
    cleft_obj_type otype,
    uint64_t offset,
    size_t *pos_io,
    uint64_t *base_offset_out,
    cleft_oid *base_oid_out
) {
    size_t pos = *pos_io;
    if (otype == CLEFT_OBJ_OFS_DELTA) {
        if (pos >= p->pack_len) {
            return CLEFT_ERR_FORMAT;
        }
        uint8_t b = p->pack_map[pos++];
        uint64_t neg = (uint64_t)(b & 0x7fu);
        while ((b & 0x80u) != 0u) {
            if (pos >= p->pack_len) {
                return CLEFT_ERR_FORMAT;
            }
            b = p->pack_map[pos++];
            neg = ((neg + 1u) << 7) | (uint64_t)(b & 0x7fu);
        }
        if (base_offset_out != NULL) {
            if (neg > offset) {
                return CLEFT_ERR_FORMAT;
            }
            *base_offset_out = offset - neg;
        }
    } else if (otype == CLEFT_OBJ_REF_DELTA) {
        size_t rawsz = cleft_oid_rawsz(alg);
        if (pos + rawsz > p->pack_len) {
            return CLEFT_ERR_FORMAT;
        }
        if (base_oid_out != NULL) {
            base_oid_out->len = (uint8_t)rawsz;
            memcpy(base_oid_out->bytes, p->pack_map + pos, rawsz);
        }
        pos += rawsz;
    } else {
        return CLEFT_ERR_FORMAT;
    }
    *pos_io = pos;
    return CLEFT_OK;
}

static int read_pack_at_offset(cleft_odb *odb, size_t pack_idx, uint64_t offset, int depth, cleft_obj_type *type_out, uint8_t **data_out, size_t *len_out, uint64_t *size_out) {
    if (depth > 512) {
        return CLEFT_ERR_FORMAT;
    }
    if (size_out == NULL && cache_get(odb, (uint32_t)pack_idx, offset, type_out, data_out, len_out)) {
        return CLEFT_OK;
    }
    const cleft_pack *p = &odb->packs[pack_idx];
    cleft_obj_type otype = CLEFT_OBJ_NONE;
    uint64_t size = 0;
    size_t pos = 0;
    if (parse_pack_entry_hdr(p, offset, &otype, &size, &pos) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    if (size_out != NULL) {
        if (otype == CLEFT_OBJ_BLOB) {
            *size_out = size;
            return CLEFT_OK;
        }
        if (parse_pack_delta_base(p, odb->hash_alg, otype, offset, &pos, NULL, NULL) != CLEFT_OK) {
            return CLEFT_ERR_FORMAT;
        }
        uint8_t hdr[32];
        size_t hdr_len = 0;
        int irc = cleft_zlib_inflate_prefix(p->pack_map + pos, p->pack_len - pos, hdr, sizeof(hdr), &hdr_len);
        if (irc != CLEFT_OK) {
            return irc;
        }
        size_t dpos = 0;
        uint64_t base_sz = 0;
        uint64_t target_sz = 0;
        if (decode_delta_hdr(hdr, hdr_len, &dpos, &base_sz, &target_sz) != CLEFT_OK) {
            return CLEFT_ERR_FORMAT;
        }
        *size_out = target_sz;
        return CLEFT_OK;
    }
    bool is_base = (otype >= CLEFT_OBJ_COMMIT && otype <= CLEFT_OBJ_TAG);
    uint64_t base_offset = 0;
    cleft_oid base_oid = {0};
    if (!is_base && parse_pack_delta_base(p, odb->hash_alg, otype, offset, &pos, &base_offset, &base_oid) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    uint8_t *buf = NULL;
    size_t blen = 0;
    int rc = cleft_zlib_inflate(p->pack_map + pos, p->pack_len - pos, &buf, &blen, (size_t)size, NULL);
    if (rc != CLEFT_OK) {
        return rc;
    }
    uint8_t *res = buf;
    size_t res_len = blen;
    cleft_obj_type res_type = otype;
    if (is_base) {
        if (blen != (size_t)size) {
            free(buf);
            return CLEFT_ERR_FORMAT;
        }
    } else {
        uint8_t *base = NULL;
        size_t base_len = 0;
        rc = otype == CLEFT_OBJ_OFS_DELTA
            ? read_pack_at_offset(odb, pack_idx, base_offset, depth + 1, &res_type, &base, &base_len, NULL)
            : read_by_oid(odb, &base_oid, depth + 1, &res_type, &base, &base_len);
        if (rc == CLEFT_OK) {
            rc = apply_delta(base, base_len, buf, blen, &res, &res_len);
            free(base);
        }
        free(buf);
        if (rc != CLEFT_OK) {
            return rc;
        }
    }
    if (depth > 0) {
        cache_put(odb, (uint32_t)pack_idx, offset, res_type, res, res_len);
    }
    *type_out = res_type;
    *data_out = res;
    *len_out = res_len;
    return CLEFT_OK;
}

static CLEFT_ODB_COLD int parse_loose_header(
    const uint8_t *buf,
    size_t buf_len,
    cleft_obj_type *type_out,
    uint64_t *size_out,
    size_t *hdr_total_out
) {
    const uint8_t *nul = memchr(buf, '\0', buf_len);
    if (nul == NULL) {
        return CLEFT_ERR_FORMAT;
    }
    size_t hdr_len = (size_t)(nul - buf);
    static const char *const k_types[4] = {"commit", "tree", "blob", "tag"};
    cleft_obj_type otype = CLEFT_OBJ_NONE;
    size_t pos = 0;
    for (int i = 0; i < 4; i++) {
        size_t klen = strlen(k_types[i]);
        if (hdr_len > klen + 1 && memcmp(buf, k_types[i], klen) == 0 && buf[klen] == ' ') {
            otype = (cleft_obj_type)(i + 1);
            pos = klen + 1;
            break;
        }
    }
    if (otype == CLEFT_OBJ_NONE) {
        return CLEFT_ERR_FORMAT;
    }
    uint64_t sz = 0;
    for (; pos < hdr_len; pos++) {
        uint8_t ch = buf[pos];
        if (ch < '0' || ch > '9') {
            return CLEFT_ERR_FORMAT;
        }
        uint64_t digit = (uint64_t)(ch - '0');
        if (sz > (UINT64_MAX - digit) / 10u) {
            return CLEFT_ERR_FORMAT;
        }
        sz = sz * 10u + digit;
    }
    *type_out = otype;
    *size_out = sz;
    *hdr_total_out = hdr_len + 1;
    return CLEFT_OK;
}

static CLEFT_ODB_COLD bool loose_open_err_skippable(int err) {
    return err == ENOENT || err == ENOTDIR || err == EACCES || err == EPERM;
}

static CLEFT_ODB_COLD int parse_loose_prefix(
    const uint8_t *comp,
    size_t comp_len,
    cleft_obj_type *otype,
    uint64_t *declared_size,
    size_t *hdr_total
) {
    uint8_t hdr[64];
    size_t hdr_len = 0;
    int rc = comp_len == 0 ? CLEFT_ERR_FORMAT : cleft_zlib_inflate_prefix(comp, comp_len, hdr, sizeof(hdr), &hdr_len);
    return rc != CLEFT_OK ? rc : parse_loose_header(hdr, hdr_len, otype, declared_size, hdr_total);
}

static CLEFT_ODB_COLD int query_loose_from_dir(
    const char *obj_dir,
    const char *hex,
    cleft_obj_type *type_out,
    uint8_t **data_out,
    size_t *len_out,
    uint64_t *size_out
) {
    char rel[CLEFT_OID_MAX_HEXSZ + 4];
    rel[0] = hex[0];
    rel[1] = hex[1];
    rel[2] = '/';
    cleft_copy_cstr(rel + 3, sizeof(rel) - 3, hex + 2);
    char *full = cleft_path_join_alloc(obj_dir, rel);
    if (full == NULL) {
        return CLEFT_ERR_NOTFOUND;
    }
    cleft_obj_type otype = CLEFT_OBJ_NONE;
    uint64_t declared_size = 0;
    size_t hdr_total = 0;
    if (size_out != NULL) {
        uint8_t comp[512];
        ssize_t n = cleft_read_prefix(full, comp, sizeof(comp));
        int saved_err = errno;
        free(full);
        if (n < 0) {
            return loose_open_err_skippable(saved_err) ? CLEFT_ERR_NOTFOUND : CLEFT_ERR_IO;
        }
        int rc = parse_loose_prefix(comp, (size_t)n, &otype, &declared_size, &hdr_total);
        if (rc != CLEFT_OK) {
            return rc;
        }
        if (otype != CLEFT_OBJ_BLOB) {
            return CLEFT_ERR_FORMAT;
        }
        *size_out = declared_size;
        return CLEFT_OK;
    }
    uint8_t *comp = NULL;
    size_t comp_len = 0;
    errno = 0;
    int rc = cleft_read_entire_file(full, &comp, &comp_len);
    free(full);
    if (rc != CLEFT_OK) {
        return (rc == CLEFT_ERR_IO && loose_open_err_skippable(errno)) ? CLEFT_ERR_NOTFOUND : rc;
    }
    size_t hint = comp_len <= 16384 ? (comp_len * 4 + 256) : 65536;
    if (parse_loose_prefix(comp, comp_len, &otype, &declared_size, &hdr_total) == CLEFT_OK) {
        uint64_t max_plausible = (uint64_t)comp_len <= (UINT64_MAX - 4096u) / 1040u
            ? (uint64_t)comp_len * 1040u + 4096u
            : UINT64_MAX;
        if (declared_size <= max_plausible && declared_size <= (uint64_t)(SIZE_MAX - hdr_total - 2u)) {
            hint = hdr_total + (size_t)declared_size + 1u;
        }
    }
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    rc = cleft_zlib_inflate(comp, comp_len, &raw, &raw_len, hint, NULL);
    free(comp);
    if (rc != CLEFT_OK) {
        return rc;
    }
    if (parse_loose_header(raw, raw_len, &otype, &declared_size, &hdr_total) != CLEFT_OK ||
        (uint64_t)(raw_len - hdr_total) != declared_size) {
        free(raw);
        return CLEFT_ERR_FORMAT;
    }
    size_t payload_len = raw_len - hdr_total;
    if (payload_len > 0) {
        memmove(raw, raw + hdr_total, payload_len);
    }
    raw[payload_len] = 0;
    *type_out = otype;
    *data_out = raw;
    *len_out = payload_len;
    return CLEFT_OK;
}

static bool odb_find_in_packs(const cleft_odb *odb, const cleft_oid *oid, size_t *pack_idx_out, uint64_t *offset_out) {
    if (lookup_in_midx(odb, oid, pack_idx_out, offset_out)) {
        return true;
    }
    for (size_t i = 0; i < odb->pack_count; i++) {
        if (lookup_in_idx(&odb->packs[i], oid, offset_out)) {
            *pack_idx_out = i;
            return true;
        }
    }
    return false;
}

static int odb_query_by_oid(
    cleft_odb *odb,
    const cleft_oid *oid,
    int depth,
    cleft_obj_type *type_out,
    uint8_t **data_out,
    size_t *len_out,
    uint64_t *size_out
) {
    size_t pack_idx = 0;
    uint64_t offset = 0;
    if (odb_find_in_packs(odb, oid, &pack_idx, &offset)) {
        return read_pack_at_offset(odb, pack_idx, offset, depth, type_out, data_out, len_out, size_out);
    }
    char hex[CLEFT_OID_MAX_HEXSZ + 1];
    cleft_oid_to_hex(oid, hex);
    for (size_t i = 0; i <= odb->alt_count; i++) {
        const char *dir = i == 0 ? odb->objects_dir : odb->alt_dirs[i - 1];
        int rc = query_loose_from_dir(dir, hex, type_out, data_out, len_out, size_out);
        if (rc != CLEFT_ERR_NOTFOUND) {
            return rc;
        }
    }
    return CLEFT_ERR_NOTFOUND;
}

static int read_by_oid(cleft_odb *odb, const cleft_oid *oid, int depth, cleft_obj_type *type_out, uint8_t **data_out, size_t *len_out) {
    return odb_query_by_oid(odb, oid, depth, type_out, data_out, len_out, NULL);
}

static CLEFT_ODB_COLD bool odb_rescan_packs(cleft_odb *odb, uint64_t seen_gen) {
    pthread_rwlock_wrlock(&odb->packs_lock);
    if (odb->pack_gen != seen_gen) {
        pthread_rwlock_unlock(&odb->packs_lock);
        return false;
    }
    for (size_t i = 0; i <= odb->alt_count; i++) {
        (void)scan_pack_dir(odb, i == 0 ? odb->objects_dir : odb->alt_dirs[i - 1]);
    }
    free_midx(odb);
    load_midx(odb, odb->objects_dir);
    odb->pack_gen++;
    pthread_rwlock_unlock(&odb->packs_lock);
    return true;
}

static int odb_query_with_rescan(
    cleft_odb *odb,
    const cleft_oid *oid,
    cleft_obj_type *type_out,
    uint8_t **data_out,
    size_t *len_out,
    uint64_t *size_out
) {
    bool rescanned = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        pthread_rwlock_rdlock(&odb->packs_lock);
        uint64_t gen = odb->pack_gen;
        int rc = odb_query_by_oid(odb, oid, 0, type_out, data_out, len_out, size_out);
        pthread_rwlock_unlock(&odb->packs_lock);
        if (rc != CLEFT_ERR_NOTFOUND || attempt == 2 || (attempt == 1 && rescanned)) {
            return rc;
        }
        if (odb_rescan_packs(odb, gen)) {
            rescanned = true;
        }
    }
    return CLEFT_ERR_NOTFOUND;
}

int cleft_odb_read(cleft_odb *odb, const cleft_oid *oid, cleft_obj_type *type_out, uint8_t **data_out, size_t *len_out) {
    return odb_query_with_rescan(odb, oid, type_out, data_out, len_out, NULL);
}

int cleft_odb_blob_size(cleft_odb *odb, const cleft_oid *oid, uint64_t *size_out) {
    return odb_query_with_rescan(odb, oid, NULL, NULL, NULL, size_out);
}
