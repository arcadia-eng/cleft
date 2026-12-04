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

static int mmap_readonly(const char *path, uint8_t **map_out, size_t *len_out) {
    *map_out = NULL;
    *len_out = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT ? CLEFT_ERR_NOTFOUND : CLEFT_ERR_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return CLEFT_ERR_IO;
    }
    size_t sz = (size_t)st.st_size;
    void *m = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) {
        return CLEFT_ERR_IO;
    }
    *map_out = (uint8_t *)m;
    *len_out = sz;
    return CLEFT_OK;
}

static int add_pack_from_dir(cleft_odb *odb, const char *pack_dir, const char *idx_name) {
    size_t name_len = strlen(idx_name);
    if (name_len < 5 || strcmp(idx_name + name_len - 4, ".idx") != 0) {
        return CLEFT_OK;
    }
    if (odb->pack_count == odb->pack_cap) {
        size_t next_cap = odb->pack_cap == 0 ? 16 : odb->pack_cap * 2;
        cleft_pack *np = realloc(odb->packs, next_cap * sizeof(cleft_pack));
        if (np == NULL) {
            return CLEFT_ERR_NOMEM;
        }
        odb->packs = np;
        odb->pack_cap = next_cap;
    }
    cleft_pack *p = &odb->packs[odb->pack_count];
    memset(p, 0, sizeof(*p));
    if (cleft_path_join(p->idx_path, sizeof(p->idx_path), pack_dir, idx_name) != CLEFT_OK) {
        return CLEFT_OK;
    }
    char pack_name[CLEFT_PATH_MAX];
    if (name_len + 2 >= sizeof(pack_name)) {
        return CLEFT_OK;
    }
    memcpy(pack_name, idx_name, name_len - 4);
    memcpy(pack_name + name_len - 4, ".pack", 6);
    if (cleft_path_join(p->pack_path, sizeof(p->pack_path), pack_dir, pack_name) != CLEFT_OK) {
        return CLEFT_OK;
    }
    if (mmap_readonly(p->idx_path, &p->idx_map, &p->idx_len) != CLEFT_OK) {
        return CLEFT_OK;
    }
    if (p->idx_len >= 8 + 256 * 4 && memcmp(p->idx_map, "\xfftOc", 4) == 0) {
        if (cleft_get_be32(p->idx_map + 4) != 2u) {
            munmap(p->idx_map, p->idx_len);
            return CLEFT_ERR_UNSUPPORTED;
        }
        p->idx_version = 2;
        p->obj_count = cleft_get_be32(p->idx_map + 8 + 255 * 4);
    } else if (odb->hash_alg == CLEFT_HASH_SHA1 && p->idx_len >= 256u * 4u + 40u) {
        uint32_t prev = 0;
        bool valid_fanout = true;
        for (size_t i = 0; i < 256; i++) {
            uint32_t cur = cleft_get_be32(p->idx_map + i * 4);
            if (cur < prev) {
                valid_fanout = false;
                break;
            }
            prev = cur;
        }
        if (!valid_fanout || p->idx_len != 256u * 4u + (size_t)prev * 24u + 40u) {
            munmap(p->idx_map, p->idx_len);
            return CLEFT_ERR_UNSUPPORTED;
        }
        p->idx_version = 1;
        p->obj_count = prev;
    } else {
        munmap(p->idx_map, p->idx_len);
        return CLEFT_ERR_UNSUPPORTED;
    }
    if (mmap_readonly(p->pack_path, &p->pack_map, &p->pack_len) != CLEFT_OK) {
        munmap(p->idx_map, p->idx_len);
        return CLEFT_OK;
    }
    if (p->pack_len < 12 || memcmp(p->pack_map, "PACK", 4) != 0) {
        munmap(p->pack_map, p->pack_len);
        munmap(p->idx_map, p->idx_len);
        return CLEFT_OK;
    }
    odb->pack_count++;
    return CLEFT_OK;
}

static int scan_pack_dir(cleft_odb *odb, const char *obj_dir) {
    char pack_dir[CLEFT_PATH_MAX];
    if (cleft_path_join(pack_dir, sizeof(pack_dir), obj_dir, "pack") != CLEFT_OK) {
        return CLEFT_OK;
    }
    DIR *d = opendir(pack_dir);
    if (d == NULL) {
        return CLEFT_OK;
    }
    int rc = CLEFT_OK;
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
    return rc;
}

static void load_midx(cleft_odb *odb, const char *obj_dir) {
    char midx_path[CLEFT_PATH_MAX];
    if (cleft_path_join(midx_path, sizeof(midx_path), obj_dir, "pack/multi-pack-index") != CLEFT_OK) {
        return;
    }
    uint8_t *map = NULL;
    size_t len = 0;
    if (mmap_readonly(midx_path, &map, &len) != CLEFT_OK) {
        return;
    }
    if (len < 12 || memcmp(map, "MIDX", 4) != 0 || map[4] != 1) {
        munmap(map, len);
        return;
    }
    uint8_t hash_ver = map[5];
    uint8_t want_ver = odb->hash_alg == CLEFT_HASH_SHA256 ? 2 : 1;
    if (hash_ver != want_ver) {
        munmap(map, len);
        return;
    }
    uint8_t chunk_count = map[6];
    uint32_t pack_count = cleft_get_be32(map + 8);
    if (12u + ((size_t)chunk_count + 1u) * 12u > len) {
        munmap(map, len);
        return;
    }
    const uint8_t *pnam = NULL;
    size_t pnam_len = 0;
    const uint8_t *oidf = NULL;
    const uint8_t *oidl = NULL;
    const uint8_t *ooff = NULL;
    const uint8_t *loff = NULL;
    size_t loff_len = 0;
    for (uint8_t i = 0; i < chunk_count; i++) {
        const uint8_t *ce = map + 12 + (size_t)i * 12;
        uint64_t off = cleft_get_be64(ce + 4);
        uint64_t next_off = cleft_get_be64(ce + 16);
        if (off > len || next_off > len || next_off < off) {
            munmap(map, len);
            return;
        }
        size_t clen = (size_t)(next_off - off);
        if (memcmp(ce, "PNAM", 4) == 0) {
            pnam = map + off;
            pnam_len = clen;
        } else if (memcmp(ce, "OIDF", 4) == 0 && clen == 256 * 4) {
            oidf = map + off;
        } else if (memcmp(ce, "OIDL", 4) == 0) {
            oidl = map + off;
        } else if (memcmp(ce, "OOFF", 4) == 0) {
            ooff = map + off;
        } else if (memcmp(ce, "LOFF", 4) == 0) {
            loff = map + off;
            loff_len = clen;
        }
    }
    if (pnam == NULL || oidf == NULL || oidl == NULL || ooff == NULL) {
        munmap(map, len);
        return;
    }
    cleft_midx *mx = calloc(1, sizeof(*mx));
    if (mx == NULL) {
        munmap(map, len);
        return;
    }
    mx->map = map;
    mx->len = len;
    mx->pack_count = pack_count;
    mx->oidf = oidf;
    mx->oidl = oidl;
    mx->ooff = ooff;
    mx->loff = loff;
    mx->loff_len = loff_len;
    mx->obj_count = cleft_get_be32(oidf + 255 * 4);
    mx->pack_map_idx = malloc((size_t)pack_count * sizeof(size_t));
    if (mx->pack_map_idx == NULL) {
        free(mx);
        munmap(map, len);
        return;
    }
    char pack_dir[CLEFT_PATH_MAX];
    (void)cleft_path_join(pack_dir, sizeof(pack_dir), obj_dir, "pack");
    size_t pos = 0;
    for (uint32_t pi = 0; pi < pack_count; pi++) {
        if (pos >= pnam_len) {
            free(mx->pack_map_idx);
            free(mx);
            munmap(map, len);
            return;
        }
        const char *idx_name = (const char *)(pnam + pos);
        size_t slen = strnlen(idx_name, pnam_len - pos);
        pos += slen + 1;
        char full_idx[CLEFT_PATH_MAX];
        (void)cleft_path_join(full_idx, sizeof(full_idx), pack_dir, idx_name);
        size_t found = SIZE_MAX;
        for (size_t k = 0; k < odb->pack_count; k++) {
            if (strcmp(odb->packs[k].idx_path, full_idx) == 0) {
                found = k;
                break;
            }
        }
        if (found == SIZE_MAX) {
            free(mx->pack_map_idx);
            free(mx);
            munmap(map, len);
            return;
        }
        mx->pack_map_idx[pi] = found;
    }
    odb->midx = mx;
}

static bool has_replace_refs(const char *common_dir) {
    if (getenv("GIT_NO_REPLACE_OBJECTS") != NULL) {
        return false;
    }
    char rep_dir[CLEFT_PATH_MAX];
    if (cleft_path_join(rep_dir, sizeof(rep_dir), common_dir, "refs/replace") == CLEFT_OK) {
        DIR *d = opendir(rep_dir);
        if (d != NULL) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0) {
                    closedir(d);
                    return true;
                }
            }
            closedir(d);
        }
    }
    char packed_path[CLEFT_PATH_MAX];
    if (cleft_path_join(packed_path, sizeof(packed_path), common_dir, "packed-refs") == CLEFT_OK) {
        uint8_t *raw = NULL;
        size_t len = 0;
        if (cleft_read_entire_file(packed_path, &raw, &len) == CLEFT_OK) {
            size_t i = 0;
            bool found = false;
            while (i < len) {
                size_t start = i;
                while (i < len && raw[i] != '\n') {
                    i++;
                }
                size_t l = i - start;
                if (i < len) {
                    i++;
                }
                if (l == 0 || raw[start] == '#' || raw[start] == '^') {
                    continue;
                }
                const uint8_t *sp = memchr(raw + start, ' ', l);
                if (sp != NULL) {
                    size_t rem = l - (size_t)(sp - (raw + start)) - 1;
                    if (rem >= 13 && memcmp(sp + 1, "refs/replace/", 13) == 0) {
                        found = true;
                        break;
                    }
                }
            }
            free(raw);
            if (found) {
                return true;
            }
        }
    }
    return false;
}

static bool unquote_alt_line(const char *src, size_t len, char *out, size_t out_sz) {
    if (len < 2 || src[0] != '"') {
        return false;
    }
    size_t pos = 1;
    size_t opos = 0;
    while (pos < len) {
        char c = src[pos++];
        if (c == '"') {
            if (opos >= out_sz) {
                return false;
            }
            out[opos] = '\0';
            return true;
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
                switch (e) {
                    case 'a': emit = '\a'; break;
                    case 'b': emit = '\b'; break;
                    case 'f': emit = '\f'; break;
                    case 'n': emit = '\n'; break;
                    case 'r': emit = '\r'; break;
                    case 't': emit = '\t'; break;
                    case 'v': emit = '\v'; break;
                    case '\\': emit = '\\'; break;
                    case '"': emit = '"'; break;
                    default: emit = e; break;
                }
            }
        }
        if (opos + 1 >= out_sz) {
            return false;
        }
        out[opos++] = emit;
    }
    return false;
}

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} alt_visited;

static bool alt_visited_has(const alt_visited *v, const char *p) {
    for (size_t i = 0; i < v->count; i++) {
        if (strcmp(v->items[i], p) == 0) {
            return true;
        }
    }
    return false;
}

static int alt_visited_add(alt_visited *v, const char *p) {
    if (v->count == v->cap) {
        size_t ncap = v->cap == 0 ? 16 : v->cap * 2;
        char **ni = realloc(v->items, ncap * sizeof(char *));
        if (ni == NULL) {
            return CLEFT_ERR_NOMEM;
        }
        v->items = ni;
        v->cap = ncap;
    }
    size_t plen = strlen(p);
    char *copy = malloc(plen + 1);
    if (copy == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    memcpy(copy, p, plen + 1);
    v->items[v->count++] = copy;
    return CLEFT_OK;
}

static int odb_push_alt(cleft_odb *odb, const char *dir) {
    if (odb->alt_count == odb->alt_cap) {
        size_t ncap = odb->alt_cap == 0 ? 8 : odb->alt_cap * 2;
        char **na = realloc(odb->alt_dirs, ncap * sizeof(char *));
        if (na == NULL) {
            return CLEFT_ERR_NOMEM;
        }
        odb->alt_dirs = na;
        odb->alt_cap = ncap;
    }
    size_t dlen = strlen(dir);
    char *copy = malloc(dlen + 1);
    if (copy == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    memcpy(copy, dir, dlen + 1);
    odb->alt_dirs[odb->alt_count++] = copy;
    return CLEFT_OK;
}

static int load_alternates_rec(cleft_odb *odb, const char *obj_dir, int depth, alt_visited *vis) {
    if (depth >= 5) {
        return CLEFT_OK;
    }
    char alt_file[CLEFT_PATH_MAX];
    if (cleft_path_join(alt_file, sizeof(alt_file), obj_dir, "info/alternates") != CLEFT_OK) {
        return CLEFT_OK;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(alt_file, &raw, &len) != CLEFT_OK) {
        return CLEFT_OK;
    }
    int rc = CLEFT_OK;
    size_t i = 0;
    while (i < len && rc == CLEFT_OK) {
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
        char line[CLEFT_PATH_MAX];
        if (raw[start] == '"') {
            if (!unquote_alt_line((const char *)(raw + start), l, line, sizeof(line))) {
                continue;
            }
            if (line[0] == '\0') {
                continue;
            }
        } else {
            if (l >= sizeof(line)) {
                continue;
            }
            memcpy(line, raw + start, l);
            line[l] = '\0';
        }
        char resolved[CLEFT_PATH_MAX];
        if (line[0] == '/') {
            snprintf(resolved, sizeof(resolved), "%s", line);
        } else {
            if (cleft_path_join(resolved, sizeof(resolved), obj_dir, line) != CLEFT_OK) {
                continue;
            }
        }
        char canon[CLEFT_PATH_MAX];
        const char *key = resolved;
        if (cleft_path_realpath(resolved, canon, sizeof(canon)) == CLEFT_OK) {
            key = canon;
        }
        if (alt_visited_has(vis, key)) {
            continue;
        }
        rc = alt_visited_add(vis, key);
        if (rc != CLEFT_OK) {
            break;
        }
        rc = odb_push_alt(odb, key);
        if (rc != CLEFT_OK) {
            break;
        }
        rc = scan_pack_dir(odb, key);
        if (rc != CLEFT_OK) {
            break;
        }
        rc = load_alternates_rec(odb, key, depth + 1, vis);
    }
    free(raw);
    return rc;
}

static int load_alternates(cleft_odb *odb) {
    alt_visited vis;
    memset(&vis, 0, sizeof(vis));
    char canon[CLEFT_PATH_MAX];
    const char *root_key = odb->objects_dir;
    if (cleft_path_realpath(odb->objects_dir, canon, sizeof(canon)) == CLEFT_OK) {
        root_key = canon;
    }
    int rc = alt_visited_add(&vis, root_key);
    if (rc == CLEFT_OK) {
        rc = load_alternates_rec(odb, odb->objects_dir, 0, &vis);
    }
    for (size_t i = 0; i < vis.count; i++) {
        free(vis.items[i]);
    }
    free(vis.items);
    return rc;
}

int cleft_odb_open(cleft_odb *odb, const char *common_dir, cleft_hash_alg alg) {
    memset(odb, 0, sizeof(*odb));
    odb->hash_alg = alg;
    if (has_replace_refs(common_dir)) {
        return CLEFT_ERR_UNSUPPORTED;
    }
    if (pthread_mutex_init(&odb->cache_mu, NULL) != 0) {
        return CLEFT_ERR_GENERIC;
    }
    if (cleft_path_join(odb->objects_dir, sizeof(odb->objects_dir), common_dir, "objects") != CLEFT_OK) {
        pthread_mutex_destroy(&odb->cache_mu);
        return CLEFT_ERR_FORMAT;
    }
    int rc = scan_pack_dir(odb, odb->objects_dir);
    if (rc != CLEFT_OK) {
        cleft_odb_close(odb);
        return rc;
    }
    load_midx(odb, odb->objects_dir);
    rc = load_alternates(odb);
    if (rc != CLEFT_OK) {
        cleft_odb_close(odb);
        return rc;
    }
    return CLEFT_OK;
}

void cleft_odb_close(cleft_odb *odb) {
    for (size_t i = 0; i < odb->alt_count; i++) {
        free(odb->alt_dirs[i]);
    }
    free(odb->alt_dirs);
    for (size_t i = 0; i < odb->pack_count; i++) {
        if (odb->packs[i].idx_map != NULL) {
            munmap(odb->packs[i].idx_map, odb->packs[i].idx_len);
        }
        if (odb->packs[i].pack_map != NULL) {
            munmap(odb->packs[i].pack_map, odb->packs[i].pack_len);
        }
    }
    free(odb->packs);
    if (odb->midx != NULL) {
        munmap(odb->midx->map, odb->midx->len);
        free(odb->midx->pack_map_idx);
        free(odb->midx);
    }
    for (size_t i = 0; i < CLEFT_DELTA_CACHE_SLOTS; i++) {
        free(odb->cache[i].data);
    }
    pthread_mutex_destroy(&odb->cache_mu);
    memset(odb, 0, sizeof(*odb));
}

static bool lookup_in_idx(const cleft_pack *p, const cleft_oid *oid, uint64_t *offset_out) {
    size_t rawsz = oid->len;
    if (p->idx_version == 1) {
        if (rawsz != CLEFT_OID_SHA1_RAWSZ) {
            return false;
        }
        const uint8_t *fanout = p->idx_map;
        uint8_t first = oid->bytes[0];
        uint32_t lo = first == 0 ? 0 : cleft_get_be32(fanout + ((size_t)first - 1) * 4);
        uint32_t hi = cleft_get_be32(fanout + (size_t)first * 4);
        const uint8_t *entries = fanout + 256 * 4;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            const uint8_t *rec = entries + (size_t)mid * 24;
            int cmp = memcmp(rec + 4, oid->bytes, rawsz);
            if (cmp == 0) {
                *offset_out = (uint64_t)cleft_get_be32(rec);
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
    const uint8_t *fanout = p->idx_map + 8;
    uint8_t first = oid->bytes[0];
    uint32_t lo = first == 0 ? 0 : cleft_get_be32(fanout + ((size_t)first - 1) * 4);
    uint32_t hi = cleft_get_be32(fanout + (size_t)first * 4);
    const uint8_t *oids = fanout + 256 * 4;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        int cmp = memcmp(oids + (size_t)mid * rawsz, oid->bytes, rawsz);
        if (cmp == 0) {
            const uint8_t *crcs = oids + (size_t)p->obj_count * rawsz;
            const uint8_t *off32 = crcs + (size_t)p->obj_count * 4;
            uint32_t o = cleft_get_be32(off32 + (size_t)mid * 4);
            if ((o & 0x80000000u) == 0u) {
                *offset_out = (uint64_t)o;
                return true;
            }
            uint32_t lidx = o & 0x7fffffffu;
            const uint8_t *off64 = off32 + (size_t)p->obj_count * 4;
            size_t need = (size_t)(off64 - p->idx_map) + ((size_t)lidx + 1) * 8;
            if (need > p->idx_len) {
                return false;
            }
            *offset_out = cleft_get_be64(off64 + (size_t)lidx * 8);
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

static bool lookup_in_midx(const cleft_odb *odb, const cleft_oid *oid, size_t *pack_idx_out, uint64_t *offset_out) {
    const cleft_midx *mx = odb->midx;
    if (mx == NULL) {
        return false;
    }
    size_t rawsz = oid->len;
    uint8_t first = oid->bytes[0];
    uint32_t lo = first == 0 ? 0 : cleft_get_be32(mx->oidf + ((size_t)first - 1) * 4);
    uint32_t hi = cleft_get_be32(mx->oidf + (size_t)first * 4);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        int cmp = memcmp(mx->oidl + (size_t)mid * rawsz, oid->bytes, rawsz);
        if (cmp == 0) {
            const uint8_t *ent = mx->ooff + (size_t)mid * 8;
            uint32_t pid = cleft_get_be32(ent);
            uint32_t off32 = cleft_get_be32(ent + 4);
            if (pid >= mx->pack_count) {
                return false;
            }
            *pack_idx_out = mx->pack_map_idx[pid];
            if ((off32 & 0x80000000u) == 0u) {
                *offset_out = (uint64_t)off32;
                return true;
            }
            uint32_t lidx = off32 & 0x7fffffffu;
            if (mx->loff == NULL || ((size_t)lidx + 1) * 8 > mx->loff_len) {
                return false;
            }
            *offset_out = cleft_get_be64(mx->loff + (size_t)lidx * 8);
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

static bool cache_get(cleft_odb *odb, uint32_t pack_idx, uint64_t offset, cleft_obj_type *type_out, uint8_t **data_out, size_t *len_out) {
    pthread_mutex_lock(&odb->cache_mu);
    for (size_t i = 0; i < CLEFT_DELTA_CACHE_SLOTS; i++) {
        cleft_delta_cache_entry *e = &odb->cache[i];
        if (e->data != NULL && e->pack_idx == pack_idx && e->offset == offset) {
            uint8_t *copy = malloc(e->len + 1);
            if (copy == NULL) {
                pthread_mutex_unlock(&odb->cache_mu);
                return false;
            }
            if (e->len > 0) {
                memcpy(copy, e->data, e->len);
            }
            copy[e->len] = 0;
            e->stamp = ++odb->cache_clock;
            *type_out = e->type;
            *data_out = copy;
            *len_out = e->len;
            pthread_mutex_unlock(&odb->cache_mu);
            return true;
        }
    }
    pthread_mutex_unlock(&odb->cache_mu);
    return false;
}

static void cache_put(cleft_odb *odb, uint32_t pack_idx, uint64_t offset, cleft_obj_type type, const uint8_t *data, size_t len) {
    if (len > 512u * 1024u) {
        return;
    }
    pthread_mutex_lock(&odb->cache_mu);
    size_t victim = 0;
    uint64_t oldest = UINT64_MAX;
    for (size_t i = 0; i < CLEFT_DELTA_CACHE_SLOTS; i++) {
        cleft_delta_cache_entry *e = &odb->cache[i];
        if (e->data != NULL && e->pack_idx == pack_idx && e->offset == offset) {
            e->stamp = ++odb->cache_clock;
            pthread_mutex_unlock(&odb->cache_mu);
            return;
        }
        if (e->data == NULL) {
            victim = i;
            oldest = 0;
        } else if (e->stamp < oldest) {
            oldest = e->stamp;
            victim = i;
        }
    }
    while (odb->cache_bytes + len > CLEFT_DELTA_CACHE_MAX_BYTES) {
        size_t ev = SIZE_MAX;
        uint64_t ev_old = UINT64_MAX;
        for (size_t i = 0; i < CLEFT_DELTA_CACHE_SLOTS; i++) {
            if (odb->cache[i].data != NULL && odb->cache[i].stamp < ev_old) {
                ev_old = odb->cache[i].stamp;
                ev = i;
            }
        }
        if (ev == SIZE_MAX) {
            break;
        }
        odb->cache_bytes -= odb->cache[ev].len;
        free(odb->cache[ev].data);
        odb->cache[ev].data = NULL;
        odb->cache[ev].len = 0;
        victim = ev;
    }
    if (odb->cache[victim].data != NULL) {
        odb->cache_bytes -= odb->cache[victim].len;
        free(odb->cache[victim].data);
        odb->cache[victim].data = NULL;
        odb->cache[victim].len = 0;
    }
    uint8_t *copy = malloc(len + 1);
    if (copy != NULL) {
        if (len > 0) {
            memcpy(copy, data, len);
        }
        copy[len] = 0;
        odb->cache[victim].pack_idx = pack_idx;
        odb->cache[victim].offset = offset;
        odb->cache[victim].type = type;
        odb->cache[victim].data = copy;
        odb->cache[victim].len = len;
        odb->cache[victim].stamp = ++odb->cache_clock;
        odb->cache_bytes += len;
    }
    pthread_mutex_unlock(&odb->cache_mu);
}

static int decode_delta_size(const uint8_t *delta, size_t dlen, size_t *pos, size_t *out_sz) {
    size_t sz = 0;
    unsigned shift = 0;
    while (*pos < dlen) {
        uint8_t b = delta[(*pos)++];
        sz |= (size_t)(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0u) {
            *out_sz = sz;
            return CLEFT_OK;
        }
        shift += 7;
        if (shift >= 63) {
            return CLEFT_ERR_FORMAT;
        }
    }
    return CLEFT_ERR_FORMAT;
}

static int apply_delta(const uint8_t *base, size_t base_len, const uint8_t *delta, size_t delta_len, uint8_t **out_buf, size_t *out_len) {
    size_t pos = 0;
    size_t expect_base = 0;
    size_t result_len = 0;
    if (decode_delta_size(delta, delta_len, &pos, &expect_base) != CLEFT_OK ||
        decode_delta_size(delta, delta_len, &pos, &result_len) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    if (expect_base != base_len) {
        return CLEFT_ERR_FORMAT;
    }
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
            if ((cmd & 0x01u) != 0u) {
                if (pos >= delta_len) {
                    free(out);
                    return CLEFT_ERR_FORMAT;
                }
                cp_off |= (uint64_t)delta[pos++];
            }
            if ((cmd & 0x02u) != 0u) {
                if (pos >= delta_len) {
                    free(out);
                    return CLEFT_ERR_FORMAT;
                }
                cp_off |= (uint64_t)delta[pos++] << 8;
            }
            if ((cmd & 0x04u) != 0u) {
                if (pos >= delta_len) {
                    free(out);
                    return CLEFT_ERR_FORMAT;
                }
                cp_off |= (uint64_t)delta[pos++] << 16;
            }
            if ((cmd & 0x08u) != 0u) {
                if (pos >= delta_len) {
                    free(out);
                    return CLEFT_ERR_FORMAT;
                }
                cp_off |= (uint64_t)delta[pos++] << 24;
            }
            if ((cmd & 0x10u) != 0u) {
                if (pos >= delta_len) {
                    free(out);
                    return CLEFT_ERR_FORMAT;
                }
                cp_size |= (uint64_t)delta[pos++];
            }
            if ((cmd & 0x20u) != 0u) {
                if (pos >= delta_len) {
                    free(out);
                    return CLEFT_ERR_FORMAT;
                }
                cp_size |= (uint64_t)delta[pos++] << 8;
            }
            if ((cmd & 0x40u) != 0u) {
                if (pos >= delta_len) {
                    free(out);
                    return CLEFT_ERR_FORMAT;
                }
                cp_size |= (uint64_t)delta[pos++] << 16;
            }
            if (cp_size == 0) {
                cp_size = 0x10000u;
            }
            if (cp_off + cp_size > base_len || out_pos + cp_size > result_len) {
                free(out);
                return CLEFT_ERR_FORMAT;
            }
            memcpy(out + out_pos, base + cp_off, (size_t)cp_size);
            out_pos += (size_t)cp_size;
        } else if (cmd != 0) {
            if (pos + cmd > delta_len || out_pos + cmd > result_len) {
                free(out);
                return CLEFT_ERR_FORMAT;
            }
            memcpy(out + out_pos, delta + pos, cmd);
            pos += cmd;
            out_pos += cmd;
        } else {
            free(out);
            return CLEFT_ERR_FORMAT;
        }
    }
    if (out_pos != result_len) {
        free(out);
        return CLEFT_ERR_FORMAT;
    }
    out[result_len] = 0;
    *out_buf = out;
    *out_len = result_len;
    return CLEFT_OK;
}

static int read_by_oid(cleft_odb *odb, const cleft_oid *oid, int depth, cleft_obj_type *type_out, uint8_t **data_out, size_t *len_out);

static int read_pack_at_offset(cleft_odb *odb, size_t pack_idx, uint64_t offset, int depth, cleft_obj_type *type_out, uint8_t **data_out, size_t *len_out) {
    if (depth > 512) {
        return CLEFT_ERR_FORMAT;
    }
    if (cache_get(odb, (uint32_t)pack_idx, offset, type_out, data_out, len_out)) {
        return CLEFT_OK;
    }
    const cleft_pack *p = &odb->packs[pack_idx];
    if (offset >= p->pack_len) {
        return CLEFT_ERR_FORMAT;
    }
    size_t pos = (size_t)offset;
    uint8_t b = p->pack_map[pos++];
    cleft_obj_type otype = (cleft_obj_type)((b >> 4) & 7u);
    uint64_t size = (uint64_t)(b & 0x0fu);
    unsigned shift = 4;
    while ((b & 0x80u) != 0u) {
        if (pos >= p->pack_len) {
            return CLEFT_ERR_FORMAT;
        }
        b = p->pack_map[pos++];
        size |= (uint64_t)(b & 0x7fu) << shift;
        shift += 7;
        if (shift >= 63) {
            return CLEFT_ERR_FORMAT;
        }
    }
    if (otype == CLEFT_OBJ_COMMIT || otype == CLEFT_OBJ_TREE || otype == CLEFT_OBJ_BLOB || otype == CLEFT_OBJ_TAG) {
        uint8_t *buf = NULL;
        size_t blen = 0;
        int rc = cleft_zlib_inflate(p->pack_map + pos, p->pack_len - pos, &buf, &blen, (size_t)size, NULL);
        if (rc != CLEFT_OK) {
            return rc;
        }
        if (blen != (size_t)size) {
            free(buf);
            return CLEFT_ERR_FORMAT;
        }
        if (depth > 0) {
            cache_put(odb, (uint32_t)pack_idx, offset, otype, buf, blen);
        }
        *type_out = otype;
        *data_out = buf;
        *len_out = blen;
        return CLEFT_OK;
    }
    uint64_t base_offset = 0;
    cleft_oid base_oid = {0};
    if (otype == CLEFT_OBJ_OFS_DELTA) {
        if (pos >= p->pack_len) {
            return CLEFT_ERR_FORMAT;
        }
        b = p->pack_map[pos++];
        uint64_t neg = (uint64_t)(b & 0x7fu);
        while ((b & 0x80u) != 0u) {
            if (pos >= p->pack_len) {
                return CLEFT_ERR_FORMAT;
            }
            b = p->pack_map[pos++];
            neg = ((neg + 1u) << 7) | (uint64_t)(b & 0x7fu);
        }
        if (neg > offset) {
            return CLEFT_ERR_FORMAT;
        }
        base_offset = offset - neg;
    } else if (otype == CLEFT_OBJ_REF_DELTA) {
        size_t rawsz = cleft_oid_rawsz(odb->hash_alg);
        if (pos + rawsz > p->pack_len) {
            return CLEFT_ERR_FORMAT;
        }
        base_oid.len = (uint8_t)rawsz;
        memcpy(base_oid.bytes, p->pack_map + pos, rawsz);
        pos += rawsz;
    } else {
        return CLEFT_ERR_FORMAT;
    }
    uint8_t *delta = NULL;
    size_t dlen = 0;
    int rc = cleft_zlib_inflate(p->pack_map + pos, p->pack_len - pos, &delta, &dlen, (size_t)size, NULL);
    if (rc != CLEFT_OK) {
        return rc;
    }
    cleft_obj_type base_type = CLEFT_OBJ_NONE;
    uint8_t *base = NULL;
    size_t base_len = 0;
    if (otype == CLEFT_OBJ_OFS_DELTA) {
        rc = read_pack_at_offset(odb, pack_idx, base_offset, depth + 1, &base_type, &base, &base_len);
    } else {
        rc = read_by_oid(odb, &base_oid, depth + 1, &base_type, &base, &base_len);
    }
    if (rc != CLEFT_OK) {
        free(delta);
        return rc;
    }
    uint8_t *res = NULL;
    size_t res_len = 0;
    rc = apply_delta(base, base_len, delta, dlen, &res, &res_len);
    free(base);
    free(delta);
    if (rc != CLEFT_OK) {
        return rc;
    }
    if (depth > 0) {
        cache_put(odb, (uint32_t)pack_idx, offset, base_type, res, res_len);
    }
    *type_out = base_type;
    *data_out = res;
    *len_out = res_len;
    return CLEFT_OK;
}

static int read_loose_from_dir(const char *obj_dir, const char *hex, cleft_obj_type *type_out, uint8_t **data_out, size_t *len_out) {
    char rel[CLEFT_OID_MAX_HEXSZ + 4];
    rel[0] = hex[0];
    rel[1] = hex[1];
    rel[2] = '/';
    snprintf(rel + 3, sizeof(rel) - 3, "%s", hex + 2);
    char full[CLEFT_PATH_MAX];
    if (cleft_path_join(full, sizeof(full), obj_dir, rel) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    uint8_t *comp = NULL;
    size_t comp_len = 0;
    int rc = cleft_read_entire_file(full, &comp, &comp_len);
    if (rc != CLEFT_OK) {
        return rc;
    }
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    size_t hint = comp_len <= 16384 ? (comp_len * 4 + 256) : 65536;
    rc = cleft_zlib_inflate(comp, comp_len, &raw, &raw_len, hint, NULL);
    free(comp);
    if (rc != CLEFT_OK) {
        return rc;
    }
    uint8_t *nul = memchr(raw, '\0', raw_len);
    if (nul == NULL) {
        free(raw);
        return CLEFT_ERR_FORMAT;
    }
    size_t hdr_len = (size_t)(nul - raw);
    uint8_t *sp = memchr(raw, ' ', hdr_len);
    if (sp == NULL) {
        free(raw);
        return CLEFT_ERR_FORMAT;
    }
    size_t tlen = (size_t)(sp - raw);
    cleft_obj_type otype = CLEFT_OBJ_NONE;
    if (tlen == 4 && memcmp(raw, "blob", 4) == 0) {
        otype = CLEFT_OBJ_BLOB;
    } else if (tlen == 4 && memcmp(raw, "tree", 4) == 0) {
        otype = CLEFT_OBJ_TREE;
    } else if (tlen == 6 && memcmp(raw, "commit", 6) == 0) {
        otype = CLEFT_OBJ_COMMIT;
    } else if (tlen == 3 && memcmp(raw, "tag", 3) == 0) {
        otype = CLEFT_OBJ_TAG;
    } else {
        free(raw);
        return CLEFT_ERR_FORMAT;
    }
    size_t payload_len = raw_len - (hdr_len + 1);
    uint8_t *payload = malloc(payload_len + 1);
    if (payload == NULL) {
        free(raw);
        return CLEFT_ERR_NOMEM;
    }
    if (payload_len > 0) {
        memcpy(payload, nul + 1, payload_len);
    }
    payload[payload_len] = 0;
    free(raw);
    *type_out = otype;
    *data_out = payload;
    *len_out = payload_len;
    return CLEFT_OK;
}

static int read_by_oid(cleft_odb *odb, const cleft_oid *oid, int depth, cleft_obj_type *type_out, uint8_t **data_out, size_t *len_out) {
    size_t pack_idx = 0;
    uint64_t offset = 0;
    if (lookup_in_midx(odb, oid, &pack_idx, &offset)) {
        return read_pack_at_offset(odb, pack_idx, offset, depth, type_out, data_out, len_out);
    }
    for (size_t i = 0; i < odb->pack_count; i++) {
        if (lookup_in_idx(&odb->packs[i], oid, &offset)) {
            return read_pack_at_offset(odb, i, offset, depth, type_out, data_out, len_out);
        }
    }
    char hex[CLEFT_OID_MAX_HEXSZ + 1];
    cleft_oid_to_hex(oid, hex);
    int rc = read_loose_from_dir(odb->objects_dir, hex, type_out, data_out, len_out);
    if (rc == CLEFT_OK) {
        return CLEFT_OK;
    }
    for (size_t i = 0; i < odb->alt_count; i++) {
        rc = read_loose_from_dir(odb->alt_dirs[i], hex, type_out, data_out, len_out);
        if (rc == CLEFT_OK) {
            return CLEFT_OK;
        }
    }
    return CLEFT_ERR_NOTFOUND;
}

int cleft_odb_read(cleft_odb *odb, const cleft_oid *oid, cleft_obj_type *type_out, uint8_t **data_out, size_t *len_out) {
    return read_by_oid(odb, oid, 0, type_out, data_out, len_out);
}
