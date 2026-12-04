#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "index.h"
#include "hash.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int decode_varint(const uint8_t *buf, size_t len, size_t *pos, uint64_t *val_out) {
    if (*pos >= len) {
        return CLEFT_ERR_FORMAT;
    }
    uint8_t c = buf[(*pos)++];
    uint64_t val = (uint64_t)(c & 0x7fu);
    while ((c & 0x80u) != 0u) {
        if (*pos >= len || val > (UINT64_MAX >> 7)) {
            return CLEFT_ERR_FORMAT;
        }
        val += 1u;
        c = buf[(*pos)++];
        val = (val << 7) | (uint64_t)(c & 0x7fu);
    }
    *val_out = val;
    return CLEFT_OK;
}

static size_t encode_varint(uint64_t value, uint8_t out[16]) {
    uint8_t tmp[16];
    size_t pos = sizeof(tmp) - 1;
    tmp[pos] = (uint8_t)(value & 0x7fu);
    while ((value >>= 7) != 0) {
        value--;
        tmp[--pos] = (uint8_t)(0x80u | (value & 0x7fu));
    }
    size_t n = sizeof(tmp) - pos;
    memcpy(out, tmp + pos, n);
    return n;
}

static void parse_tree_ext_root(const uint8_t *data, size_t len, size_t rawsz, cleft_index *idx) {
    if (len < 6 || data[0] != '\0') {
        return;
    }
    size_t pos = 1;
    const uint8_t *nl = memchr(data + pos, '\n', len - pos);
    if (nl == NULL) {
        return;
    }
    char hdr[64];
    size_t hlen = (size_t)(nl - (data + pos));
    if (hlen == 0 || hlen >= sizeof(hdr)) {
        return;
    }
    memcpy(hdr, data + pos, hlen);
    hdr[hlen] = '\0';
    long count = strtol(hdr, NULL, 10);
    if (count < 0) {
        return;
    }
    size_t oid_pos = (size_t)(nl - data) + 1;
    if (oid_pos + rawsz > len) {
        return;
    }
    memset(&idx->root_tree_oid, 0, sizeof(idx->root_tree_oid));
    idx->root_tree_oid.len = (uint8_t)rawsz;
    memcpy(idx->root_tree_oid.bytes, data + oid_pos, rawsz);
    idx->has_root_tree = true;
}

int cleft_index_read(const char *path, cleft_hash_alg alg, cleft_index *idx) {
    memset(idx, 0, sizeof(*idx));
    idx->hash_alg = alg;
    cleft_arena_init(&idx->arena, 262144);

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        cleft_arena_free(&idx->arena);
        return errno == ENOENT ? CLEFT_ERR_NOTFOUND : CLEFT_ERR_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        cleft_arena_free(&idx->arena);
        return CLEFT_ERR_IO;
    }
#if defined(__APPLE__)
    idx->index_mtime = st.st_mtimespec;
#else
    idx->index_mtime = st.st_mtim;
#endif
    size_t rawsz = cleft_oid_rawsz(alg);
    if (st.st_size < (off_t)(12 + rawsz)) {
        close(fd);
        cleft_arena_free(&idx->arena);
        return CLEFT_ERR_FORMAT;
    }
    size_t file_len = (size_t)st.st_size;
    void *m = mmap(NULL, file_len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) {
        cleft_arena_free(&idx->arena);
        return CLEFT_ERR_IO;
    }
    idx->mmap_base = (uint8_t *)m;
    idx->mmap_len = file_len;

    const uint8_t *buf = idx->mmap_base;
    if (memcmp(buf, "DIRC", 4) != 0) {
        cleft_index_free(idx);
        return CLEFT_ERR_FORMAT;
    }
    uint32_t ver = cleft_get_be32(buf + 4);
    uint32_t cnt = cleft_get_be32(buf + 8);
    if (ver < 2 || ver > 4) {
        cleft_index_free(idx);
        return CLEFT_ERR_UNSUPPORTED;
    }
    idx->version = ver;
    idx->count = cnt;
    if (cnt > 0) {
        idx->entries = calloc(cnt, sizeof(cleft_index_entry));
        if (idx->entries == NULL) {
            cleft_index_free(idx);
            return CLEFT_ERR_NOMEM;
        }
    }

    size_t end_data = file_len - rawsz;
    size_t pos = 12;
    cleft_buf prev_path;
    cleft_buf_init(&prev_path);

    for (uint32_t i = 0; i < cnt; i++) {
        size_t entry_start = pos;
        size_t fixed = 40 + rawsz + 2;
        if (pos + fixed > end_data) {
            cleft_buf_free(&prev_path);
            cleft_index_free(idx);
            return CLEFT_ERR_FORMAT;
        }
        cleft_index_entry *e = &idx->entries[i];
        e->ctime_sec = cleft_get_be32(buf + pos);
        e->ctime_nsec = cleft_get_be32(buf + pos + 4);
        e->mtime_sec = cleft_get_be32(buf + pos + 8);
        e->mtime_nsec = cleft_get_be32(buf + pos + 12);
        e->dev = cleft_get_be32(buf + pos + 16);
        e->ino = cleft_get_be32(buf + pos + 20);
        e->mode = cleft_get_be32(buf + pos + 24);
        e->uid = cleft_get_be32(buf + pos + 28);
        e->gid = cleft_get_be32(buf + pos + 32);
        e->file_size = cleft_get_be32(buf + pos + 36);
        pos += 40;
        e->oid.len = (uint8_t)rawsz;
        memcpy(e->oid.bytes, buf + pos, rawsz);
        pos += rawsz;
        e->flags = cleft_get_be16(buf + pos);
        pos += 2;
        if ((e->flags & CLEFT_CE_STAGEMASK) != 0) {
            idx->has_unmerged = true;
        }
        if ((e->flags & CLEFT_CE_EXTENDED) != 0) {
            if (ver < 3 || pos + 2 > end_data) {
                cleft_buf_free(&prev_path);
                cleft_index_free(idx);
                return CLEFT_ERR_FORMAT;
            }
            e->ext_flags = cleft_get_be16(buf + pos);
            pos += 2;
        }
        if (ver < 4) {
            const uint8_t *nul = memchr(buf + pos, '\0', end_data - pos);
            if (nul == NULL) {
                cleft_buf_free(&prev_path);
                cleft_index_free(idx);
                return CLEFT_ERR_FORMAT;
            }
            size_t plen = (size_t)(nul - (buf + pos));
            e->path = (const char *)(buf + pos);
            e->path_len = (uint32_t)plen;
            size_t entry_len = (pos - entry_start) + plen;
            size_t pad = 8 - (entry_len & 7u);
            pos = entry_start + entry_len + pad;
            if (pos > end_data) {
                cleft_buf_free(&prev_path);
                cleft_index_free(idx);
                return CLEFT_ERR_FORMAT;
            }
        } else {
            uint64_t strip_len = 0;
            if (decode_varint(buf, end_data, &pos, &strip_len) != CLEFT_OK) {
                cleft_buf_free(&prev_path);
                cleft_index_free(idx);
                return CLEFT_ERR_FORMAT;
            }
            if (strip_len > prev_path.len) {
                cleft_buf_free(&prev_path);
                cleft_index_free(idx);
                return CLEFT_ERR_FORMAT;
            }
            const uint8_t *nul = memchr(buf + pos, '\0', end_data - pos);
            if (nul == NULL) {
                cleft_buf_free(&prev_path);
                cleft_index_free(idx);
                return CLEFT_ERR_FORMAT;
            }
            size_t suflen = (size_t)(nul - (buf + pos));
            prev_path.len -= (size_t)strip_len;
            if (cleft_buf_append(&prev_path, buf + pos, suflen) != CLEFT_OK) {
                cleft_buf_free(&prev_path);
                cleft_index_free(idx);
                return CLEFT_ERR_NOMEM;
            }
            pos = (size_t)(nul - buf) + 1;
            char *stored = cleft_arena_strndup(&idx->arena, prev_path.data, prev_path.len);
            if (stored == NULL) {
                cleft_buf_free(&prev_path);
                cleft_index_free(idx);
                return CLEFT_ERR_NOMEM;
            }
            e->path = stored;
            e->path_len = (uint32_t)prev_path.len;
        }
    }
    cleft_buf_free(&prev_path);

    while (pos + 8 <= end_data) {
        const uint8_t *sig = buf + pos;
        uint32_t ext_len = cleft_get_be32(buf + pos + 4);
        pos += 8;
        if (pos + ext_len > end_data) {
            break;
        }
        if (memcmp(sig, "TREE", 4) == 0) {
            parse_tree_ext_root(buf + pos, ext_len, rawsz, idx);
        } else if (memcmp(sig, "link", 4) == 0 || memcmp(sig, "sdir", 4) == 0) {
            idx->has_split_or_sparse = true;
        } else if (sig[0] < 'A' || sig[0] > 'Z') {
            idx->has_split_or_sparse = true;
        }
        pos += ext_len;
    }

    return CLEFT_OK;
}

void cleft_index_free(cleft_index *idx) {
    free(idx->entries);
    cleft_arena_free(&idx->arena);
    if (idx->mmap_base != NULL) {
        munmap(idx->mmap_base, idx->mmap_len);
    }
    memset(idx, 0, sizeof(*idx));
}

static int ts_cmp_u32(uint32_t sec, uint32_t nsec, const struct timespec *ts) {
    uint32_t tsec = (uint32_t)ts->tv_sec;
    uint32_t tnsec = (uint32_t)ts->tv_nsec;
    if (sec != tsec) {
        return sec < tsec ? -1 : 1;
    }
    if (nsec != tnsec) {
        return nsec < tnsec ? -1 : 1;
    }
    return 0;
}

bool cleft_oid_is_empty_blob(const cleft_oid *oid) {
    static const uint8_t empty_sha1[CLEFT_OID_SHA1_RAWSZ] = {
        0xe6, 0x9d, 0xe2, 0x9b, 0xb2, 0xd1, 0xd6, 0x43, 0x4b, 0x8b,
        0x29, 0xae, 0x77, 0x5a, 0xd8, 0xc2, 0xe4, 0x8c, 0x53, 0x91
    };
    static const uint8_t empty_sha256[CLEFT_OID_SHA256_RAWSZ] = {
        0x47, 0x3a, 0x0f, 0x4c, 0x3b, 0xe8, 0xa9, 0x36, 0x81, 0xa2, 0x67, 0xe3, 0xb1, 0xe9, 0xa7, 0xdc,
        0xda, 0x11, 0x85, 0x43, 0x6f, 0xe1, 0x41, 0xf7, 0x74, 0x91, 0x20, 0xa3, 0x03, 0x72, 0x18, 0x13
    };
    if (oid->len == CLEFT_OID_SHA1_RAWSZ) {
        return memcmp(oid->bytes, empty_sha1, sizeof(empty_sha1)) == 0;
    }
    if (oid->len == CLEFT_OID_SHA256_RAWSZ) {
        return memcmp(oid->bytes, empty_sha256, sizeof(empty_sha256)) == 0;
    }
    return false;
}

bool cleft_index_entry_is_certifiable(const cleft_index_entry *e, const struct timespec *index_mtime) {
    if ((e->flags & CLEFT_CE_STAGEMASK) != 0) {
        return false;
    }
    if ((e->flags & CLEFT_CE_VALID) != 0) {
        return false;
    }
    if ((e->ext_flags & (CLEFT_CE_EXT_SKIP_WORKTREE | CLEFT_CE_EXT_INTENT_TO_ADD)) != 0) {
        return false;
    }
    if (e->mode != 0100644u && e->mode != 0100755u && e->mode != 0120000u) {
        return false;
    }
    if (e->ctime_sec == 0 && e->ctime_nsec == 0 &&
        e->mtime_sec == 0 && e->mtime_nsec == 0 &&
        e->file_size == 0) {
        return false;
    }
    if (e->file_size == 0 && !cleft_oid_is_empty_blob(&e->oid)) {
        return false;
    }
    if (ts_cmp_u32(e->mtime_sec, e->mtime_nsec, index_mtime) >= 0) {
        return false;
    }
    if (ts_cmp_u32(e->ctime_sec, e->ctime_nsec, index_mtime) >= 0) {
        return false;
    }
    return true;
}

bool cleft_index_entry_matches_stat(const cleft_index_entry *e, const struct stat *st, bool trust_ctime, bool file_mode) {
    if (e->mode == 0120000u) {
        if (!S_ISLNK(st->st_mode)) {
            return false;
        }
    } else if (e->mode == 0100644u || e->mode == 0100755u) {
        if (!S_ISREG(st->st_mode)) {
            return false;
        }
        if (file_mode) {
            bool want_exec = (e->mode == 0100755u);
            bool have_exec = (st->st_mode & 0100u) != 0;
            if (want_exec != have_exec) {
                return false;
            }
        }
    } else {
        return false;
    }
    if ((uint32_t)st->st_size != e->file_size || (e->file_size == 0 && st->st_size != 0)) {
        return false;
    }
    if ((uint32_t)st->st_ino != e->ino || (uint32_t)st->st_dev != e->dev) {
        return false;
    }
    if ((uint32_t)st->st_uid != e->uid || (uint32_t)st->st_gid != e->gid) {
        return false;
    }
#if defined(__APPLE__)
    uint32_t m_sec = (uint32_t)st->st_mtimespec.tv_sec;
    uint32_t m_nsec = (uint32_t)st->st_mtimespec.tv_nsec;
    uint32_t c_sec = (uint32_t)st->st_ctimespec.tv_sec;
    uint32_t c_nsec = (uint32_t)st->st_ctimespec.tv_nsec;
#else
    uint32_t m_sec = (uint32_t)st->st_mtim.tv_sec;
    uint32_t m_nsec = (uint32_t)st->st_mtim.tv_nsec;
    uint32_t c_sec = (uint32_t)st->st_ctim.tv_sec;
    uint32_t c_nsec = (uint32_t)st->st_ctim.tv_nsec;
#endif
    if (m_sec != e->mtime_sec || m_nsec != e->mtime_nsec) {
        return false;
    }
    if (trust_ctime) {
        if (c_sec != e->ctime_sec || c_nsec != e->ctime_nsec) {
            return false;
        }
    }
    return true;
}

void cleft_index_entry_set_stat(cleft_index_entry *e, const struct stat *st) {
#if defined(__APPLE__)
    e->ctime_sec = (uint32_t)st->st_ctimespec.tv_sec;
    e->ctime_nsec = (uint32_t)st->st_ctimespec.tv_nsec;
    e->mtime_sec = (uint32_t)st->st_mtimespec.tv_sec;
    e->mtime_nsec = (uint32_t)st->st_mtimespec.tv_nsec;
#else
    e->ctime_sec = (uint32_t)st->st_ctim.tv_sec;
    e->ctime_nsec = (uint32_t)st->st_ctim.tv_nsec;
    e->mtime_sec = (uint32_t)st->st_mtim.tv_sec;
    e->mtime_nsec = (uint32_t)st->st_mtim.tv_nsec;
#endif
    e->dev = (uint32_t)st->st_dev;
    e->ino = (uint32_t)st->st_ino;
    e->uid = (uint32_t)st->st_uid;
    e->gid = (uint32_t)st->st_gid;
    e->file_size = (uint32_t)st->st_size;
}

typedef struct ct_node ct_node;
struct ct_node {
    const char *name;
    size_t name_len;
    size_t entry_count;
    cleft_oid tree_oid;
    ct_node **children;
    size_t child_count;
    size_t child_cap;
};

static int ct_child_name_cmp(const void *va, const void *vb) {
    const ct_node *a = *(const ct_node *const *)va;
    const ct_node *b = *(const ct_node *const *)vb;
    size_t minl = a->name_len < b->name_len ? a->name_len : b->name_len;
    int c = memcmp(a->name, b->name, minl);
    if (c != 0) {
        return c;
    }
    if (a->name_len == b->name_len) {
        return 0;
    }
    return a->name_len < b->name_len ? -1 : 1;
}

static ct_node *ct_add_child(ct_node *parent, const char *name, size_t name_len, cleft_arena *arena) {
    ct_node *ch = cleft_arena_alloc(arena, sizeof(ct_node), 8);
    if (ch == NULL) {
        return NULL;
    }
    memset(ch, 0, sizeof(*ch));
    ch->name = name;
    ch->name_len = name_len;
    if (parent->child_count == parent->child_cap) {
        size_t ncap = parent->child_cap == 0 ? 8 : parent->child_cap * 2;
        ct_node **nc = realloc(parent->children, ncap * sizeof(ct_node *));
        if (nc == NULL) {
            return NULL;
        }
        parent->children = nc;
        parent->child_cap = ncap;
    }
    parent->children[parent->child_count++] = ch;
    return ch;
}

static void ct_free_arrays(ct_node *node) {
    for (size_t i = 0; i < node->child_count; i++) {
        ct_free_arrays(node->children[i]);
    }
    free(node->children);
}

static int ct_build_range(
    ct_node *node, const cleft_index_entry *entries, size_t count,
    size_t start, size_t prefix, cleft_hash_alg alg, cleft_arena *arena
) {
    cleft_buf raw;
    cleft_buf_init(&raw);
    size_t i = start;
    int rc = CLEFT_OK;
    while (i < count) {
        const cleft_index_entry *e = &entries[i];
        if (e->path_len < prefix ||
            (prefix != 0 && memcmp(e->path, entries[start].path, prefix) != 0)) {
            break;
        }
        if ((e->flags & CLEFT_CE_STAGEMASK) != 0) {
            rc = CLEFT_ERR_UNSUPPORTED;
            break;
        }
        const char *name = e->path + prefix;
        size_t len = e->path_len - prefix;
        const char *slash = memchr(name, '/', len);
        const cleft_oid *oid = &e->oid;
        uint32_t mode = e->mode;
        if (slash != NULL) {
            len = (size_t)(slash - name);
            ct_node *child = ct_add_child(node, name, len, arena);
            if (child == NULL) {
                rc = CLEFT_ERR_NOMEM;
                break;
            }
            rc = ct_build_range(child, entries, count, i, prefix + len + 1, alg, arena);
            if (rc != CLEFT_OK) {
                break;
            }
            i += child->entry_count;
            mode = 040000u;
            oid = &child->tree_oid;
        } else {
            i++;
        }
        char mode_str[16];
        int mlen = snprintf(mode_str, sizeof(mode_str), "%o ", mode);
        if (mlen < 0 ||
            cleft_buf_append(&raw, mode_str, (size_t)mlen) != CLEFT_OK ||
            cleft_buf_append(&raw, name, len) != CLEFT_OK ||
            cleft_buf_append_ch(&raw, '\0') != CLEFT_OK ||
            cleft_buf_append(&raw, oid->bytes, oid->len) != CLEFT_OK) {
            rc = CLEFT_ERR_NOMEM;
            break;
        }
    }
    node->entry_count = i - start;
    if (rc == CLEFT_OK) {
        rc = cleft_hash_git_object(alg, "tree", raw.data, raw.len, false, &node->tree_oid);
    }
    cleft_buf_free(&raw);
    if (node->child_count > 1) {
        qsort(node->children, node->child_count, sizeof(ct_node *), ct_child_name_cmp);
    }
    return rc;
}

static int ct_serialize(const ct_node *node, cleft_buf *out) {
    if (node->name_len > 0) {
        if (cleft_buf_append(out, node->name, node->name_len) != CLEFT_OK) {
            return CLEFT_ERR_NOMEM;
        }
    }
    if (cleft_buf_append_ch(out, '\0') != CLEFT_OK) {
        return CLEFT_ERR_NOMEM;
    }
    if (cleft_buf_appendf(out, "%zu %zu\n", node->entry_count, node->child_count) != CLEFT_OK) {
        return CLEFT_ERR_NOMEM;
    }
    if (cleft_buf_append(out, node->tree_oid.bytes, node->tree_oid.len) != CLEFT_OK) {
        return CLEFT_ERR_NOMEM;
    }
    for (size_t i = 0; i < node->child_count; i++) {
        int rc = ct_serialize(node->children[i], out);
        if (rc != CLEFT_OK) {
            return rc;
        }
    }
    return CLEFT_OK;
}

static int build_cache_tree_ext(const cleft_index_entry *entries, size_t count, cleft_hash_alg alg, cleft_buf *ext_out) {
    cleft_arena arena;
    cleft_arena_init(&arena, 65536);
    ct_node root;
    memset(&root, 0, sizeof(root));
    int rc = ct_build_range(&root, entries, count, 0, 0, alg, &arena);
    if (rc == CLEFT_OK) {
        rc = ct_serialize(&root, ext_out);
    }
    ct_free_arrays(&root);
    cleft_arena_free(&arena);
    return rc;
}

int cleft_index_write(
    const char *path,
    int version,
    cleft_hash_alg alg,
    const cleft_index_entry *entries,
    size_t count,
    bool emit_cache_tree
) {
    if (version < 2 || version > 4) {
        version = 4;
    }
    bool need_ext = false;
    for (size_t i = 0; i < count; i++) {
        if (entries[i].ext_flags != 0) {
            need_ext = true;
            break;
        }
    }
    if (need_ext && version < 3) {
        version = 3;
    }
    size_t rawsz = cleft_oid_rawsz(alg);
    cleft_buf out;
    cleft_buf_init(&out);
    if (cleft_buf_reserve(&out, 12 + count * (48 + rawsz + 24)) != CLEFT_OK) {
        return CLEFT_ERR_NOMEM;
    }

    uint8_t hdr[12];
    memcpy(hdr, "DIRC", 4);
    cleft_put_be32(hdr + 4, (uint32_t)version);
    cleft_put_be32(hdr + 8, (uint32_t)count);
    (void)cleft_buf_append(&out, hdr, 12);

    const char *prev_path = "";
    size_t prev_len = 0;

    for (size_t i = 0; i < count; i++) {
        const cleft_index_entry *e = &entries[i];
        size_t entry_start = out.len;
        uint8_t fixed[40 + CLEFT_OID_MAX_RAWSZ + 4];
        cleft_put_be32(fixed + 0, e->ctime_sec);
        cleft_put_be32(fixed + 4, e->ctime_nsec);
        cleft_put_be32(fixed + 8, e->mtime_sec);
        cleft_put_be32(fixed + 12, e->mtime_nsec);
        cleft_put_be32(fixed + 16, e->dev);
        cleft_put_be32(fixed + 20, e->ino);
        cleft_put_be32(fixed + 24, e->mode);
        cleft_put_be32(fixed + 28, e->uid);
        cleft_put_be32(fixed + 32, e->gid);
        cleft_put_be32(fixed + 36, e->file_size);
        memcpy(fixed + 40, e->oid.bytes, rawsz);
        uint16_t flags = (uint16_t)(e->path_len < CLEFT_CE_NAMEMASK ? e->path_len : CLEFT_CE_NAMEMASK);
        flags = (uint16_t)(flags | (e->flags & (CLEFT_CE_STAGEMASK | CLEFT_CE_VALID)));
        size_t flen = 40 + rawsz + 2;
        if (e->ext_flags != 0) {
            flags = (uint16_t)(flags | CLEFT_CE_EXTENDED);
            cleft_put_be16(fixed + 40 + rawsz, flags);
            cleft_put_be16(fixed + 40 + rawsz + 2, e->ext_flags);
            flen += 2;
        } else {
            cleft_put_be16(fixed + 40 + rawsz, flags);
        }
        if (cleft_buf_append(&out, fixed, flen) != CLEFT_OK) {
            cleft_buf_free(&out);
            return CLEFT_ERR_NOMEM;
        }
        if (version < 4) {
            if (cleft_buf_append(&out, e->path, e->path_len) != CLEFT_OK) {
                cleft_buf_free(&out);
                return CLEFT_ERR_NOMEM;
            }
            size_t entry_len = out.len - entry_start;
            size_t pad = 8 - (entry_len & 7u);
            static const uint8_t zeros[8] = {0};
            if (cleft_buf_append(&out, zeros, pad) != CLEFT_OK) {
                cleft_buf_free(&out);
                return CLEFT_ERR_NOMEM;
            }
        } else {
            size_t common = 0;
            size_t max_c = prev_len < e->path_len ? prev_len : e->path_len;
            while (common < max_c && prev_path[common] == e->path[common]) {
                common++;
            }
            uint64_t strip_len = (uint64_t)(prev_len - common);
            uint8_t vbuf[16];
            size_t vlen = encode_varint(strip_len, vbuf);
            if (cleft_buf_append(&out, vbuf, vlen) != CLEFT_OK ||
                cleft_buf_append(&out, e->path + common, e->path_len - common) != CLEFT_OK ||
                cleft_buf_append_ch(&out, '\0') != CLEFT_OK) {
                cleft_buf_free(&out);
                return CLEFT_ERR_NOMEM;
            }
            prev_path = e->path;
            prev_len = e->path_len;
        }
    }

    if (emit_cache_tree && count > 0) {
        cleft_buf tree_ext;
        cleft_buf_init(&tree_ext);
        if (build_cache_tree_ext(entries, count, alg, &tree_ext) == CLEFT_OK && tree_ext.len <= UINT32_MAX) {
            uint8_t ehdr[8];
            memcpy(ehdr, "TREE", 4);
            cleft_put_be32(ehdr + 4, (uint32_t)tree_ext.len);
            (void)cleft_buf_append(&out, ehdr, 8);
            (void)cleft_buf_append(&out, tree_ext.data, tree_ext.len);
        }
        cleft_buf_free(&tree_ext);
    }

    cleft_oid cksum;
    (void)cleft_hash_buffer(alg, out.data, out.len, &cksum);
    if (cleft_buf_append(&out, cksum.bytes, cksum.len) != CLEFT_OK) {
        cleft_buf_free(&out);
        return CLEFT_ERR_NOMEM;
    }

    char lock_path[CLEFT_PATH_MAX];
    int n = snprintf(lock_path, sizeof(lock_path), "%s.lock", path);
    if (n < 0 || (size_t)n >= sizeof(lock_path)) {
        cleft_buf_free(&out);
        return CLEFT_ERR_FORMAT;
    }
    int fd = open(lock_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    if (fd < 0) {
        cleft_buf_free(&out);
        return CLEFT_ERR_IO;
    }
    int rc = cleft_write_all(fd, out.data, out.len);
    if (close(fd) != 0 && rc == CLEFT_OK) {
        rc = CLEFT_ERR_IO;
    }
    cleft_buf_free(&out);
    if (rc != CLEFT_OK) {
        unlink(lock_path);
        return rc;
    }
    if (rename(lock_path, path) != 0) {
        unlink(lock_path);
        return CLEFT_ERR_IO;
    }
    return CLEFT_OK;
}
