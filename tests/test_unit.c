#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "../src/cleft.h"
#include "../src/config.h"
#include "../src/dedupe.h"
#include "../src/gc.h"
#include "../src/hash.h"
#include "../src/index.h"
#include "../src/inflate.h"
#include "../src/odb.h"
#include "../src/refs.h"
#include "../src/tree.h"
#include "../src/util.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int g_passed = 0;

static void check_hex(const cleft_oid *oid, const char *expected, const char *label) {
    char hex[CLEFT_OID_MAX_HEXSZ + 1];
    cleft_oid_to_hex(oid, hex);
    if (strcmp(hex, expected) != 0) {
        fprintf(stderr, "FAIL %s: got %s want %s\n", label, hex, expected);
        exit(1);
    }
    g_passed++;
}

static void test_hashes(void) {
    cleft_oid oid;

    assert(cleft_hash_buffer(CLEFT_HASH_SHA1, "", 0, &oid) == CLEFT_OK);
    check_hex(&oid, "da39a3ee5e6b4b0d3255bfef95601890afd80709", "sha1_empty");

    assert(cleft_hash_buffer(CLEFT_HASH_SHA1, "abc", 3, &oid) == CLEFT_OK);
    check_hex(&oid, "a9993e364706816aba3e25717850c26c9cd0d89d", "sha1_abc");

    const char *long_s = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    assert(cleft_hash_buffer(CLEFT_HASH_SHA1, long_s, strlen(long_s), &oid) == CLEFT_OK);
    check_hex(&oid, "84983e441c3bd26ebaae4aa1f95129e5e54670f1", "sha1_long");

    assert(cleft_hash_git_object(CLEFT_HASH_SHA1, "blob", "", 0, true, &oid) == CLEFT_OK);
    check_hex(&oid, "e69de29bb2d1d6434b8b29ae775ad8c2e48c5391", "git_empty_blob_sha1");

    assert(cleft_hash_git_object(CLEFT_HASH_SHA1, "blob", "hello\n", 6, true, &oid) == CLEFT_OK);
    check_hex(&oid, "ce013625030ba8dba906f756967f9e9ca394464a", "git_hello_blob_sha1");

    assert(cleft_hash_buffer(CLEFT_HASH_SHA256, "", 0, &oid) == CLEFT_OK);
    check_hex(&oid, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "sha256_empty");

    assert(cleft_hash_buffer(CLEFT_HASH_SHA256, "abc", 3, &oid) == CLEFT_OK);
    check_hex(&oid, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256_abc");

    assert(cleft_hash_git_object(CLEFT_HASH_SHA256, "blob", "", 0, false, &oid) == CLEFT_OK);
    check_hex(&oid, "473a0f4c3be8a93681a267e3b1e9a7dcda1185436fe141f7749120a303721813", "git_empty_blob_sha256");
}

static void test_inflate(void) {
    static const uint8_t z_hello[] = {
        0x78, 0x9c, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0xe7, 0x02, 0x00, 0x08, 0x4b, 0x02, 0x1f
    };
    uint8_t *out = NULL;
    size_t len = 0;
    size_t consumed = 0;
    assert(cleft_zlib_inflate(z_hello, sizeof(z_hello), &out, &len, 6, &consumed) == CLEFT_OK);
    assert(len == 6);
    assert(memcmp(out, "hello\n", 6) == 0);
    assert(consumed == sizeof(z_hello));
    free(out);
    g_passed++;

    static const uint8_t z_stored[] = {
        0x78, 0x01, 0x01, 0x04, 0x00, 0xfb, 0xff, 't', 'e', 's', 't', 0x04, 0x5d, 0x01, 0xc1
    };
    assert(cleft_zlib_inflate(z_stored, sizeof(z_stored), &out, &len, 4, &consumed) == CLEFT_OK);
    assert(len == 4);
    assert(memcmp(out, "test", 4) == 0);
    free(out);
    g_passed++;

    static const uint8_t z_bad_adler[] = {
        0x78, 0x01, 0x01, 0x04, 0x00, 0xfb, 0xff, 't', 'e', 's', 't', 0x00, 0x00, 0x00, 0x00
    };
    assert(cleft_zlib_inflate(z_bad_adler, sizeof(z_bad_adler), &out, &len, 4, NULL) != CLEFT_OK);
    g_passed++;
}

static void test_path_safety(void) {
    assert(cleft_path_is_safe("a/b/c.txt", 9));
    assert(cleft_path_is_safe(".gitignore", 10));
    assert(cleft_path_is_safe("src/.gitattributes", 18));
    assert(!cleft_path_is_safe("", 0));
    assert(!cleft_path_is_safe("/etc/passwd", 11));
    assert(!cleft_path_is_safe("a/../b", 6));
    assert(!cleft_path_is_safe("../secret", 9));
    assert(!cleft_path_is_safe("a/./b", 5));
    assert(!cleft_path_is_safe(".git/config", 11));
    assert(!cleft_path_is_safe("sub/.GIT/hooks", 14));
    assert(!cleft_path_is_safe("a//b", 4));
    assert(!cleft_path_is_safe("a/b/", 4));
    g_passed++;
}

static void test_index_v4_roundtrip(void) {
    char tmpl[] = "/tmp/cleft-unit-XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);
    char idx_path[CLEFT_PATH_MAX];
    assert(cleft_path_join(idx_path, sizeof(idx_path), dir, "index") == CLEFT_OK);

    cleft_index_entry entries[4];
    memset(entries, 0, sizeof(entries));
    static const char *paths[4] = {
        "a/very/deeply/nested/directory/structure/with/a/super/long/prefix/for/bijective/varint/testing/over/one/hundred/twenty/eight/bytes/alpha.c",
        "a/very/deeply/nested/directory/structure/with/a/super/long/prefix/for/bijective/varint/testing/over/one/hundred/twenty/eight/bytes/beta.c",
        "b.txt",
        "dir/sub/exec.sh"
    };
    for (int i = 0; i < 4; i++) {
        entries[i].mode = i == 3 ? 0100755u : 0100644u;
        entries[i].file_size = (uint32_t)(10 + i);
        entries[i].mtime_sec = 1700000000u;
        entries[i].ctime_sec = 1700000000u;
        entries[i].dev = 1;
        entries[i].ino = (uint32_t)(100 + i);
        entries[i].path = paths[i];
        entries[i].path_len = (uint32_t)strlen(paths[i]);
        assert(cleft_hash_git_object(CLEFT_HASH_SHA1, "blob", paths[i], strlen(paths[i]), false, &entries[i].oid) == CLEFT_OK);
    }

    assert(cleft_index_write(idx_path, 4, CLEFT_HASH_SHA1, entries, 4, false) == CLEFT_OK);
    struct stat plain;
    assert(stat(idx_path, &plain) == 0 && plain.st_size >= CLEFT_OID_SHA1_RAWSZ);
    size_t tree_pos = (size_t)plain.st_size - CLEFT_OID_SHA1_RAWSZ;
    assert(cleft_index_write(idx_path, 4, CLEFT_HASH_SHA1, entries, 4, true) == CLEFT_OK);

    cleft_index read_back;
    assert(cleft_index_read(idx_path, CLEFT_HASH_SHA1, &read_back) == CLEFT_OK);
    assert(read_back.version == 4);
    assert(read_back.count == 4);
    assert(read_back.has_root_tree);
    size_t end = read_back.mmap_len - CLEFT_OID_SHA1_RAWSZ;
    assert(tree_pos + 8 < end);
    const uint8_t *tree = read_back.mmap_base + tree_pos;
    assert(memcmp(tree, "TREE", 4) == 0 && cleft_get_be32(tree + 4) == end - tree_pos - 8);
    cleft_oid sum;
    assert(cleft_hash_buffer(CLEFT_HASH_SHA1, read_back.mmap_base, end, &sum) == CLEFT_OK);
    assert(memcmp(read_back.mmap_base + end, sum.bytes, CLEFT_OID_SHA1_RAWSZ) == 0);
    for (int i = 0; i < 4; i++) {
        assert(read_back.entries[i].path_len == strlen(paths[i]));
        assert(strcmp(read_back.entries[i].path, paths[i]) == 0);
        assert(read_back.entries[i].mode == entries[i].mode);
        assert(cleft_oid_eq(&read_back.entries[i].oid, &entries[i].oid));
    }
    cleft_index_free(&read_back);

    assert(cleft_index_write(idx_path, 2, CLEFT_HASH_SHA1, entries, 4, true) == CLEFT_OK);
    assert(cleft_index_read(idx_path, CLEFT_HASH_SHA1, &read_back) == CLEFT_OK);
    assert(read_back.version == 2);
    assert(read_back.count == 4);
    assert(read_back.has_root_tree);
    for (int i = 0; i < 4; i++) {
        assert(strcmp(read_back.entries[i].path, paths[i]) == 0);
    }
    cleft_index_free(&read_back);

    assert(cleft_index_write(idx_path, 4, CLEFT_HASH_SHA256, entries, 0, false) == CLEFT_OK);
    assert(cleft_index_read(idx_path, CLEFT_HASH_SHA256, &read_back) == CLEFT_OK);
    assert(read_back.version == 4);
    assert(read_back.count == 0);
    cleft_index_free(&read_back);

    (void)cleft_rm_rf(dir);
    g_passed += 3;
}

static void test_relpath(void) {
    char out[CLEFT_PATH_MAX];
    assert(cleft_path_relpath("/tmp/repo/.git/worktrees/wt1", "/tmp/wt1/.git", out, sizeof(out)) == CLEFT_OK);
    assert(strcmp(out, "../../../../wt1/.git") == 0);
    assert(cleft_path_relpath("/tmp/wt1", "/tmp/repo/.git/worktrees/wt1", out, sizeof(out)) == CLEFT_OK);
    assert(strcmp(out, "../repo/.git/worktrees/wt1") == 0);
    g_passed++;
}

static void test_config_auto_include(void) {
    char tmpl[] = "/tmp/cleft-unit-cfg-XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);
    char cfg_path[CLEFT_PATH_MAX];
    assert(cleft_path_join(cfg_path, sizeof(cfg_path), dir, "config") == CLEFT_OK);

    cleft_config cfg;
    cleft_config_init(&cfg);
    assert(cfg.auto_include == true);
    assert(cfg.is_bare == false);

    const char *c1 = "[core]\n\tbare = true\n[cleft]\n\tautoInclude = false\n";
    assert(cleft_write_file_atomic(cfg_path, c1, strlen(c1), 0644) == CLEFT_OK);
    assert(cleft_config_load(dir, dir, NULL, &cfg) == CLEFT_OK);
    assert(cfg.is_bare == true);
    assert(cfg.auto_include == false);

    const char *c2 = "[cleft]\n\tautoInclude = true\n";
    assert(cleft_write_file_atomic(cfg_path, c2, strlen(c2), 0644) == CLEFT_OK);
    assert(cleft_config_load(dir, dir, NULL, &cfg) == CLEFT_OK);
    assert(cfg.is_bare == false);
    assert(cfg.auto_include == true);

    (void)cleft_rm_rf(dir);
    g_passed += 3;
}

static void test_gitignore_match(void) {
    assert(cleft_gitignore_match_path("node_modules", "node_modules", false, true, true));
    assert(cleft_gitignore_match_path("node_modules", "packages/app/node_modules", false, true, true));
    assert(!cleft_gitignore_match_path("node_modules", "node_modules", false, false, true));

    assert(cleft_gitignore_match_path("packages/*/node_modules", "packages/web/node_modules", true, true, false));
    assert(!cleft_gitignore_match_path("packages/*/node_modules", "packages/a/b/node_modules", true, true, false));

    assert(cleft_gitignore_match_path("**/.env.local", ".env.local", true, false, false));
    assert(cleft_gitignore_match_path("**/.env.local", "a/.env.local", true, false, false));
    assert(cleft_gitignore_match_path("**/.env.local", "a/b/c/.env.local", true, false, false));
    assert(!cleft_gitignore_match_path("**/.env.local", "a/.env", true, false, false));

    assert(cleft_gitignore_match_path("a/**/b", "a/b", true, false, false));
    assert(cleft_gitignore_match_path("a/**/b", "a/x/b", true, false, false));
    assert(cleft_gitignore_match_path("a/**/b", "a/x/y/b", true, false, false));
    assert(!cleft_gitignore_match_path("a/**/b", "a/x/c", true, false, false));

    assert(cleft_gitignore_match_path("build/**", "build/out.o", true, false, false));
    assert(cleft_gitignore_match_path("build/**", "build/sub/out.o", true, false, false));
    assert(!cleft_gitignore_match_path("build/**", "build", true, true, false));

    assert(cleft_gitignore_match_path("[a-c]?.log", "b1.log", false, false, false));
    assert(!cleft_gitignore_match_path("[a-c]?.log", "d1.log", false, false, false));

    assert(cleft_gitignore_prefix_could_match("packages/*/node_modules", "packages", true));
    assert(cleft_gitignore_prefix_could_match("packages/*/node_modules", "packages/web", true));
    assert(!cleft_gitignore_prefix_could_match("packages/*/node_modules", "other", true));
    assert(cleft_gitignore_prefix_could_match("**/.env.local", "any/deep/dir", true));
    g_passed += 4;
}

static void test_symlink_containment(void) {
    assert(cleft_path_is_within("/tmp/repo", "/tmp/repo"));
    assert(cleft_path_is_within("/tmp/repo", "/tmp/repo/a/b"));
    assert(!cleft_path_is_within("/tmp/repo", "/tmp/repo2/a"));
    assert(!cleft_path_is_within("/tmp/repo", "/etc/passwd"));

    char tmpl[] = "/tmp/cleft-unit-sym-XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);
    char root_real[CLEFT_PATH_MAX];
    assert(cleft_path_realpath(dir, root_real, sizeof(root_real)) == CLEFT_OK);

    char sub[CLEFT_PATH_MAX];
    char target_f[CLEFT_PATH_MAX];
    char good_link[CLEFT_PATH_MAX];
    char bad_abs[CLEFT_PATH_MAX];
    char bad_rel[CLEFT_PATH_MAX];
    char bad_dangle[CLEFT_PATH_MAX];
    assert(cleft_path_join(sub, sizeof(sub), root_real, "a/b") == CLEFT_OK);
    assert(cleft_mkdir_p(sub, 0755) == CLEFT_OK);
    assert(cleft_path_join(target_f, sizeof(target_f), root_real, "a/ok.txt") == CLEFT_OK);
    assert(cleft_write_file_atomic(target_f, "ok\n", 3, 0644) == CLEFT_OK);
    assert(cleft_path_join(good_link, sizeof(good_link), root_real, "a/b/good") == CLEFT_OK);
    assert(symlink("../ok.txt", good_link) == 0);
    assert(cleft_symlink_within_root(root_real, "a/b/good", "../ok.txt"));

    assert(cleft_path_join(bad_abs, sizeof(bad_abs), root_real, "a/b/abs") == CLEFT_OK);
    assert(symlink("/etc/passwd", bad_abs) == 0);
    assert(!cleft_symlink_within_root(root_real, "a/b/abs", "/etc/passwd"));

    assert(cleft_path_join(bad_rel, sizeof(bad_rel), root_real, "a/b/rel") == CLEFT_OK);
    assert(symlink("../../../../etc/passwd", bad_rel) == 0);
    assert(!cleft_symlink_within_root(root_real, "a/b/rel", "../../../../etc/passwd"));

    assert(cleft_path_join(bad_dangle, sizeof(bad_dangle), root_real, "a/b/dangle") == CLEFT_OK);
    assert(symlink("../../../definitely-outside-missing", bad_dangle) == 0);
    assert(!cleft_symlink_within_root(root_real, "a/b/dangle", "../../../definitely-outside-missing"));

    (void)cleft_rm_rf(dir);
    g_passed += 2;
}


bool cleft_sha1_dc_scalar(uint32_t state[5], const uint8_t block[64]);

uint64_t cleft_sha1_dc_mask(const uint32_t w[80]);
const uint32_t *cleft_sha1_dc_schedule(int candidate, int *step);

static uint32_t rotl32(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32u - n));
}

static uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static void reference_sha1_dm(int type, int k, unsigned b, uint32_t dm[80]) {
    uint32_t dw[85];
    memset(dw, 0, sizeof(dw));
    uint32_t bit = 1u << b;
    dw[k + 20] = bit;
    if (type == 2) {
        dw[k + 6] = rotr32(bit, 1);
        dw[k + 8] = rotr32(bit, 1);
    }
    for (int i = k + 16; i < 80; i++) {
        dw[i + 5] = rotl32(dw[i + 2] ^ dw[i - 3] ^ dw[i - 9] ^ dw[i - 11], 1);
    }
    for (int i = k - 1; i >= -5; i--) {
        dw[i + 5] = rotr32(dw[i + 21], 1) ^ dw[i + 18] ^ dw[i + 13] ^ dw[i + 7];
    }
    for (int i = 0; i < 80; i++) {
        dm[i] = dw[i + 5] ^ rotl32(dw[i + 4], 5) ^ dw[i + 3] ^
                rotl32(dw[i + 2] ^ dw[i + 1] ^ dw[i], 30);
    }
}

static bool reference_sha1_filter(int type, int k, unsigned b, const uint32_t w[80]) {
    static const uint8_t k_ubc[6] = {15, 50, 147, 85, 182, 55};
    for (size_t i = 0; i < 6; i++) {
        uint8_t e = k_ubc[i];
        int t = k + (int)(e & 31u);
        if ((e & 0x80u) != 0u && type != 2) {
            continue;
        }
        if (t + 1 < 78) {
            unsigned sh = b + ((unsigned)(e >> 5) & 3u);
            if ((((w[t] >> sh) ^ (w[t + 1] >> (sh + 5))) & 1u) == 0u) {
                return false;
            }
        }
    }
    return true;
}

static void check_sha1_candidates(const uint32_t w[80], bool check_schedules) {
    static const uint8_t ranges[5][3] = {
        {0, 42, 52}, {1, 46, 50}, {2, 45, 58}, {3, 46, 46}, {3, 49, 51}
    };
    uint64_t expected = 0;
    int count = 0;
    for (size_t i = 0; i < 5; i++) {
        int family = ranges[i][0];
        int type = family / 2 + 1;
        unsigned b = (unsigned)(family % 2) * 2u;
        for (int k = ranges[i][1]; k <= ranges[i][2]; k++) {
            int candidate = family * 17 + (k - 42);
            if (reference_sha1_filter(type, k, b, w)) {
                expected |= UINT64_C(1) << candidate;
            }
            if (check_schedules) {
                uint32_t dm[80];
                reference_sha1_dm(type, k, b, dm);
                int step;
                const uint32_t *actual = cleft_sha1_dc_schedule(candidate, &step);
                assert(step == k + (type == 1 ? 10 : 12));
                assert(memcmp(dm, actual, sizeof(dm)) == 0);
            }
            count++;
        }
    }
    assert(count == 34);
    assert(cleft_sha1_dc_mask(w) == expected);
}

static void test_sha1_candidates(void) {
    uint32_t w[80] = {0};
    check_sha1_candidates(w, true);
    for (int i = 0; i < 80; i++) {
        w[i] = 31u;
    }
    check_sha1_candidates(w, false);
    for (int t = 57; t < 80; t++) {
        for (unsigned bit = 0; bit < 10; bit++) {
            w[t] ^= 1u << bit;
            check_sha1_candidates(w, false);
            w[t] ^= 1u << bit;
        }
    }

    uint32_t seed = 0x9e3779b9u;
    for (int trial = 0; trial < 1024; trial++) {
        for (int i = 0; i < 80; i++) {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            w[i] = seed;
        }
        check_sha1_candidates(w, false);
    }
    g_passed++;
}

static void check_sha1_dc(const void *data, size_t len, int expected) {
    cleft_hash_ctx scalar;
    cleft_hash_init(&scalar, CLEFT_HASH_SHA1, true);
    uint8_t padded[384] = {0};
    assert(len <= sizeof(padded) - 9);
    size_t total = (len + 9 + 63) & ~(size_t)63;
    memcpy(padded, data, len);
    padded[len] = 0x80u;
    cleft_put_be64(padded + total - 8, (uint64_t)len * 8u);
    for (size_t i = 0; i < total; i += 64) {
        if (cleft_sha1_dc_scalar(scalar.state, padded + i)) {
            scalar.collision_found = true;
        }
    }

    cleft_hash_ctx ctx;
    cleft_oid oid;
    cleft_hash_init(&ctx, CLEFT_HASH_SHA1, true);
    cleft_hash_update(&ctx, data, len);
    assert(cleft_hash_final(&ctx, &oid) == expected);
    assert(ctx.collision_found == scalar.collision_found);
    cleft_oid plain;
    assert(cleft_hash_buffer(CLEFT_HASH_SHA1, data, len, &plain) == CLEFT_OK);
    assert(oid.len == 20 && cleft_oid_eq(&oid, &plain));
    for (size_t i = 0; i < 5; i++) {
        assert(cleft_get_be32(oid.bytes + i * 4) == scalar.state[i]);
    }
    g_passed++;
}

static void test_sha1_dc_collision(void) {
    static const size_t lengths[] = {0, 55, 56, 63, 64, 65, 128};
    uint8_t input[128];
    for (size_t i = 0; i < sizeof(input); i++) {
        input[i] = (uint8_t)(i * 197u + 31u);
    }
    check_sha1_dc("abc", 3, CLEFT_OK);
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        check_sha1_dc(input, lengths[i], CLEFT_OK);
    }

    static const uint8_t shattered1[320] = {
        0x25, 0x50, 0x44, 0x46, 0x2d, 0x31, 0x2e, 0x33, 0x0a, 0x25, 0xe2, 0xe3, 0xcf, 0xd3, 0x0a, 0x0a,
        0x0a, 0x31, 0x20, 0x30, 0x20, 0x6f, 0x62, 0x6a, 0x0a, 0x3c, 0x3c, 0x2f, 0x57, 0x69, 0x64, 0x74,
        0x68, 0x20, 0x32, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x48, 0x65, 0x69, 0x67, 0x68, 0x74, 0x20, 0x33,
        0x20, 0x30, 0x20, 0x52, 0x2f, 0x54, 0x79, 0x70, 0x65, 0x20, 0x34, 0x20, 0x30, 0x20, 0x52, 0x2f,
        0x53, 0x75, 0x62, 0x74, 0x79, 0x70, 0x65, 0x20, 0x35, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x46, 0x69,
        0x6c, 0x74, 0x65, 0x72, 0x20, 0x36, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x43, 0x6f, 0x6c, 0x6f, 0x72,
        0x53, 0x70, 0x61, 0x63, 0x65, 0x20, 0x37, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x4c, 0x65, 0x6e, 0x67,
        0x74, 0x68, 0x20, 0x38, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x42, 0x69, 0x74, 0x73, 0x50, 0x65, 0x72,
        0x43, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x20, 0x38, 0x3e, 0x3e, 0x0a, 0x73, 0x74,
        0x72, 0x65, 0x61, 0x6d, 0x0a, 0xff, 0xd8, 0xff, 0xfe, 0x00, 0x24, 0x53, 0x48, 0x41, 0x2d, 0x31,
        0x20, 0x69, 0x73, 0x20, 0x64, 0x65, 0x61, 0x64, 0x21, 0x21, 0x21, 0x21, 0x21, 0x85, 0x2f, 0xec,
        0x09, 0x23, 0x39, 0x75, 0x9c, 0x39, 0xb1, 0xa1, 0xc6, 0x3c, 0x4c, 0x97, 0xe1, 0xff, 0xfe, 0x01,
        0x73, 0x46, 0xdc, 0x91, 0x66, 0xb6, 0x7e, 0x11, 0x8f, 0x02, 0x9a, 0xb6, 0x21, 0xb2, 0x56, 0x0f,
        0xf9, 0xca, 0x67, 0xcc, 0xa8, 0xc7, 0xf8, 0x5b, 0xa8, 0x4c, 0x79, 0x03, 0x0c, 0x2b, 0x3d, 0xe2,
        0x18, 0xf8, 0x6d, 0xb3, 0xa9, 0x09, 0x01, 0xd5, 0xdf, 0x45, 0xc1, 0x4f, 0x26, 0xfe, 0xdf, 0xb3,
        0xdc, 0x38, 0xe9, 0x6a, 0xc2, 0x2f, 0xe7, 0xbd, 0x72, 0x8f, 0x0e, 0x45, 0xbc, 0xe0, 0x46, 0xd2,
        0x3c, 0x57, 0x0f, 0xeb, 0x14, 0x13, 0x98, 0xbb, 0x55, 0x2e, 0xf5, 0xa0, 0xa8, 0x2b, 0xe3, 0x31,
        0xfe, 0xa4, 0x80, 0x37, 0xb8, 0xb5, 0xd7, 0x1f, 0x0e, 0x33, 0x2e, 0xdf, 0x93, 0xac, 0x35, 0x00,
        0xeb, 0x4d, 0xdc, 0x0d, 0xec, 0xc1, 0xa8, 0x64, 0x79, 0x0c, 0x78, 0x2c, 0x76, 0x21, 0x56, 0x60,
        0xdd, 0x30, 0x97, 0x91, 0xd0, 0x6b, 0xd0, 0xaf, 0x3f, 0x98, 0xcd, 0xa4, 0xbc, 0x46, 0x29, 0xb1
    };
    static const uint8_t shattered2[320] = {
        0x25, 0x50, 0x44, 0x46, 0x2d, 0x31, 0x2e, 0x33, 0x0a, 0x25, 0xe2, 0xe3, 0xcf, 0xd3, 0x0a, 0x0a,
        0x0a, 0x31, 0x20, 0x30, 0x20, 0x6f, 0x62, 0x6a, 0x0a, 0x3c, 0x3c, 0x2f, 0x57, 0x69, 0x64, 0x74,
        0x68, 0x20, 0x32, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x48, 0x65, 0x69, 0x67, 0x68, 0x74, 0x20, 0x33,
        0x20, 0x30, 0x20, 0x52, 0x2f, 0x54, 0x79, 0x70, 0x65, 0x20, 0x34, 0x20, 0x30, 0x20, 0x52, 0x2f,
        0x53, 0x75, 0x62, 0x74, 0x79, 0x70, 0x65, 0x20, 0x35, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x46, 0x69,
        0x6c, 0x74, 0x65, 0x72, 0x20, 0x36, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x43, 0x6f, 0x6c, 0x6f, 0x72,
        0x53, 0x70, 0x61, 0x63, 0x65, 0x20, 0x37, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x4c, 0x65, 0x6e, 0x67,
        0x74, 0x68, 0x20, 0x38, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x42, 0x69, 0x74, 0x73, 0x50, 0x65, 0x72,
        0x43, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x20, 0x38, 0x3e, 0x3e, 0x0a, 0x73, 0x74,
        0x72, 0x65, 0x61, 0x6d, 0x0a, 0xff, 0xd8, 0xff, 0xfe, 0x00, 0x24, 0x53, 0x48, 0x41, 0x2d, 0x31,
        0x20, 0x69, 0x73, 0x20, 0x64, 0x65, 0x61, 0x64, 0x21, 0x21, 0x21, 0x21, 0x21, 0x85, 0x2f, 0xec,
        0x09, 0x23, 0x39, 0x75, 0x9c, 0x39, 0xb1, 0xa1, 0xc6, 0x3c, 0x4c, 0x97, 0xe1, 0xff, 0xfe, 0x01,
        0x7f, 0x46, 0xdc, 0x93, 0xa6, 0xb6, 0x7e, 0x01, 0x3b, 0x02, 0x9a, 0xaa, 0x1d, 0xb2, 0x56, 0x0b,
        0x45, 0xca, 0x67, 0xd6, 0x88, 0xc7, 0xf8, 0x4b, 0x8c, 0x4c, 0x79, 0x1f, 0xe0, 0x2b, 0x3d, 0xf6,
        0x14, 0xf8, 0x6d, 0xb1, 0x69, 0x09, 0x01, 0xc5, 0x6b, 0x45, 0xc1, 0x53, 0x0a, 0xfe, 0xdf, 0xb7,
        0x60, 0x38, 0xe9, 0x72, 0x72, 0x2f, 0xe7, 0xad, 0x72, 0x8f, 0x0e, 0x49, 0x04, 0xe0, 0x46, 0xc2,
        0x30, 0x57, 0x0f, 0xe9, 0xd4, 0x13, 0x98, 0xab, 0xe1, 0x2e, 0xf5, 0xbc, 0x94, 0x2b, 0xe3, 0x35,
        0x42, 0xa4, 0x80, 0x2d, 0x98, 0xb5, 0xd7, 0x0f, 0x2a, 0x33, 0x2e, 0xc3, 0x7f, 0xac, 0x35, 0x14,
        0xe7, 0x4d, 0xdc, 0x0f, 0x2c, 0xc1, 0xa8, 0x74, 0xcd, 0x0c, 0x78, 0x30, 0x5a, 0x21, 0x56, 0x64,
        0x61, 0x30, 0x97, 0x89, 0x60, 0x6b, 0xd0, 0xbf, 0x3f, 0x98, 0xcd, 0xa8, 0x04, 0x46, 0x29, 0xa1
    };
    cleft_oid oid1;
    cleft_oid oid2;
    assert(cleft_hash_buffer(CLEFT_HASH_SHA1, shattered1, sizeof(shattered1), &oid1) == CLEFT_OK);
    assert(cleft_hash_buffer(CLEFT_HASH_SHA1, shattered2, sizeof(shattered2), &oid2) == CLEFT_OK);
    check_hex(&oid1, "f92d74e3874587aaf443d1db961d4e26dde13e9c", "shattered1_sha1");
    check_hex(&oid2, "f92d74e3874587aaf443d1db961d4e26dde13e9c", "shattered2_sha1");

    check_sha1_dc(shattered1, sizeof(shattered1), CLEFT_ERR_FORMAT);
    check_sha1_dc(shattered2, sizeof(shattered2), CLEFT_ERR_FORMAT);

    uint8_t clean[320];
    memcpy(clean, shattered1, sizeof(clean));
    clean[319] ^= 0x01u;
    check_sha1_dc(clean, sizeof(clean), CLEFT_OK);
}

static void test_index_certifiable_and_nsec(void) {
    struct timespec idx_mtime;
    idx_mtime.tv_sec = 1700000010;
    idx_mtime.tv_nsec = 0;

    cleft_index_entry e;
    memset(&e, 0, sizeof(e));
    e.mode = 0100644u;
    assert(cleft_hash_git_object(CLEFT_HASH_SHA1, "blob", "", 0, false, &e.oid) == CLEFT_OK);
    assert(cleft_oid_is_empty_blob(&e.oid));
    assert(!cleft_index_entry_is_certifiable(&e, &idx_mtime));

    e.mtime_sec = 1700000000u;
    e.ctime_sec = 1700000000u;
    assert(cleft_index_entry_is_certifiable(&e, &idx_mtime));

    cleft_oid empty256;
    assert(cleft_hash_git_object(CLEFT_HASH_SHA256, "blob", "", 0, false, &empty256) == CLEFT_OK);
    assert(cleft_oid_is_empty_blob(&empty256));

    assert(cleft_hash_git_object(CLEFT_HASH_SHA1, "blob", "nonempty", 8, false, &e.oid) == CLEFT_OK);
    assert(!cleft_oid_is_empty_blob(&e.oid));
    e.file_size = 0;
    assert(!cleft_index_entry_is_certifiable(&e, &idx_mtime));

    e.file_size = 8;
    e.dev = 7;
    e.ino = 42;
    e.uid = 1000;
    e.gid = 1000;
    e.mtime_sec = 1700000000u;
    e.mtime_nsec = 0;
    e.ctime_sec = 1700000000u;
    e.ctime_nsec = 0;
    assert(cleft_index_entry_is_certifiable(&e, &idx_mtime));

    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_mode = S_IFREG | 0644u;
    st.st_size = 8;
    st.st_dev = 7;
    st.st_ino = 42;
    st.st_uid = 1000;
    st.st_gid = 1000;
#if defined(__APPLE__)
    st.st_mtimespec.tv_sec = 1700000000;
    st.st_mtimespec.tv_nsec = 0;
    st.st_ctimespec.tv_sec = 1700000000;
    st.st_ctimespec.tv_nsec = 0;
#else
    st.st_mtim.tv_sec = 1700000000;
    st.st_mtim.tv_nsec = 0;
    st.st_ctim.tv_sec = 1700000000;
    st.st_ctim.tv_nsec = 0;
#endif
    assert(cleft_index_entry_matches_stat(&e, &st, true, true));

#if defined(__APPLE__)
    st.st_mtimespec.tv_nsec = 500000000;
#else
    st.st_mtim.tv_nsec = 500000000;
#endif
    assert(!cleft_index_entry_matches_stat(&e, &st, false, true));

#if defined(__APPLE__)
    st.st_mtimespec.tv_nsec = 0;
    st.st_ctimespec.tv_nsec = 123456;
#else
    st.st_mtim.tv_nsec = 0;
    st.st_ctim.tv_nsec = 123456;
#endif
    assert(!cleft_index_entry_matches_stat(&e, &st, true, true));
    assert(cleft_index_entry_matches_stat(&e, &st, false, true));

    e.file_size = 0x80000000u;
    st.st_size = (off_t)(1ULL << 32);
    assert(!cleft_index_entry_matches_stat(&e, &st, false, true));
    st.st_size = (off_t)(1ULL << 31);
    assert(cleft_index_entry_matches_stat(&e, &st, false, true));
    cleft_index_entry set_e;
    memset(&set_e, 0, sizeof(set_e));
    st.st_size = (off_t)(1ULL << 32);
    cleft_index_entry_set_stat(&set_e, &st);
    assert(set_e.file_size == 0x80000000u);
    g_passed += 4;
}

static void test_sparse_rules(void) {
    const char *cone = "/*\n!/*/\n/src/\n!/src/*/\n/src/a/\n";
    size_t clen = strlen(cone);
    assert(cleft_sparse_match_rules(cone, clen, true, false, "root.txt"));
    assert(cleft_sparse_match_rules(cone, clen, true, false, "src/top.txt"));
    assert(cleft_sparse_match_rules(cone, clen, true, false, "src/a/f.txt"));
    assert(cleft_sparse_match_rules(cone, clen, true, false, "src/a/sub/g.txt"));
    assert(!cleft_sparse_match_rules(cone, clen, true, false, "src/b/f.txt"));
    assert(!cleft_sparse_match_rules(cone, clen, true, false, "docs/d.txt"));

    const char *noncone = "src/*.c\ndocs/\na/**/m.txt\n";
    size_t nlen = strlen(noncone);
    assert(cleft_sparse_match_rules(noncone, nlen, false, false, "src/x.c"));
    assert(!cleft_sparse_match_rules(noncone, nlen, false, false, "src/sub/g.c"));
    assert(cleft_sparse_match_rules(noncone, nlen, false, false, "docs/f.txt"));
    assert(cleft_sparse_match_rules(noncone, nlen, false, false, "packages/docs/f.txt"));
    assert(cleft_sparse_match_rules(noncone, nlen, false, false, "packages/docs/deep/z.txt"));
    assert(cleft_sparse_match_rules(noncone, nlen, false, false, "a/m.txt"));
    assert(cleft_sparse_match_rules(noncone, nlen, false, false, "a/b/c/m.txt"));
    assert(!cleft_sparse_match_rules(noncone, nlen, false, false, "other.txt"));

    static const char k_bad_cone[] = "/dir\\\0/\n";
    assert(!cleft_sparse_match_rules(k_bad_cone, sizeof(k_bad_cone) - 1, true, false, "root.txt"));

    char tiny[8];
    assert(!cleft_path_join_rel("/base", "/0123456789", tiny, sizeof(tiny)));
    assert(cleft_path_join_rel("/base", "/abc", tiny, sizeof(tiny)) && strcmp(tiny, "/abc") == 0);

    assert(!cleft_sparse_match_rules("", 0, false, false, "root.txt"));
    assert(!cleft_sparse_match_rules("# empty\n\n", 9, false, false, "Docs/guide.md"));
    assert(cleft_sparse_match_rules("", 0, true, false, "root.txt"));
    assert(!cleft_sparse_match_rules("", 0, true, false, "Docs/guide.md"));

    const char *md_neg_docs = "*.md\n!/Docs/\n";
    assert(cleft_sparse_match_rules(md_neg_docs, strlen(md_neg_docs), false, false, "Docs/guide.md"));
    assert(cleft_sparse_match_rules(md_neg_docs, strlen(md_neg_docs), false, false, "Docs/sub/deep.md"));
    assert(!cleft_sparse_match_rules(md_neg_docs, strlen(md_neg_docs), false, false, "Docs/info.txt"));
    assert(cleft_sparse_match_rules(md_neg_docs, strlen(md_neg_docs), false, false, "root.md"));

    const char *star_neg_docs = "/*\n!/Docs/\n";
    assert(!cleft_sparse_match_rules(star_neg_docs, strlen(star_neg_docs), false, false, "Docs/guide.md"));
    assert(!cleft_sparse_match_rules(star_neg_docs, strlen(star_neg_docs), false, false, "Docs/sub/deep.md"));
    assert(cleft_sparse_match_rules(star_neg_docs, strlen(star_neg_docs), false, false, "a/b.txt"));
    assert(cleft_sparse_match_rules(star_neg_docs, strlen(star_neg_docs), false, false, "root.txt"));

    const char *docs_neg_md = "/Docs/\n!*.md\n";
    assert(!cleft_sparse_match_rules(docs_neg_md, strlen(docs_neg_md), false, false, "Docs/guide.md"));
    assert(cleft_sparse_match_rules(docs_neg_md, strlen(docs_neg_md), false, false, "Docs/info.txt"));

    const char *nested_reinc = "/a/\n!/a/b/\n/a/b/c/\n";
    assert(cleft_sparse_match_rules(nested_reinc, strlen(nested_reinc), false, false, "a/b/c/g.txt"));
    assert(!cleft_sparse_match_rules(nested_reinc, strlen(nested_reinc), false, false, "a/b/f.txt"));
    assert(cleft_sparse_match_rules(nested_reinc, strlen(nested_reinc), false, false, "a/top.txt"));

    const char *ic_cone = "/*\n!/*/\n/docs/\n!/docs/*/\n/docs/sub/\n";
    assert(cleft_sparse_match_rules(ic_cone, strlen(ic_cone), true, true, "Docs/guide.md"));
    assert(cleft_sparse_match_rules(ic_cone, strlen(ic_cone), true, true, "Docs/SUB/deep.md"));
    assert(!cleft_sparse_match_rules(ic_cone, strlen(ic_cone), true, true, "Docs/Other/x.md"));
    assert(!cleft_sparse_match_rules(ic_cone, strlen(ic_cone), true, false, "Docs/guide.md"));

    const char *ic_noncone = "docs/\n";
    assert(cleft_sparse_match_rules(ic_noncone, strlen(ic_noncone), false, true, "Docs/guide.md"));
    assert(!cleft_sparse_match_rules(ic_noncone, strlen(ic_noncone), false, false, "Docs/guide.md"));
    assert(cleft_sparse_match_rules("*.MD\n", 5, false, true, "Docs/guide.md"));
    assert(cleft_sparse_match_rules("*.md\n!/docs/\n", 14, false, true, "Docs/guide.md"));
    assert(!cleft_sparse_match_rules("/*\n!/docs/\n", 12, false, true, "Docs/guide.md"));

    const char bom_rules[] = "\xEF\xBB\xBF/app/\n/lib/   \n/sp\\ \n/sp2\\   \n/bs\\\\ \n";
    size_t bom_len = sizeof(bom_rules) - 1;
    assert(cleft_sparse_match_rules(bom_rules, bom_len, false, false, "app/start"));
    assert(cleft_sparse_match_rules(bom_rules, bom_len, false, false, "lib/core"));
    assert(cleft_sparse_match_rules(bom_rules, bom_len, false, false, "sp "));
    assert(!cleft_sparse_match_rules(bom_rules, bom_len, false, false, "sp"));
    assert(cleft_sparse_match_rules(bom_rules, bom_len, false, false, "sp2 "));
    assert(!cleft_sparse_match_rules(bom_rules, bom_len, false, false, "sp2  "));
    assert(cleft_sparse_match_rules(bom_rules, bom_len, false, false, "bs\\"));
    assert(!cleft_sparse_match_rules(bom_rules, bom_len, false, false, "bs\\ "));

    const char *bom_cone = "\xEF\xBB\xBF/*\n!/*/\n/app/ \n";
    assert(cleft_sparse_match_rules(bom_cone, strlen(bom_cone), true, false, "root.txt"));
    assert(cleft_sparse_match_rules(bom_cone, strlen(bom_cone), true, false, "app/start"));
    assert(!cleft_sparse_match_rules(bom_cone, strlen(bom_cone), true, false, "other/x"));

    const char *noncone_in_cone = "/api/build.sh\n!/api/\n";
    assert(cleft_sparse_match_rules(noncone_in_cone, strlen(noncone_in_cone), true, false, "api/build.sh"));
    assert(!cleft_sparse_match_rules(noncone_in_cone, strlen(noncone_in_cone), true, false, "api/other.txt"));
    assert(!cleft_sparse_match_rules(noncone_in_cone, strlen(noncone_in_cone), true, false, "other/skip.txt"));

    const char *unanchored_in_cone = "/*\n!/*/\napi/\n";
    assert(cleft_sparse_match_rules(unanchored_in_cone, strlen(unanchored_in_cone), true, false, "sub/api/file.txt"));
    assert(cleft_sparse_match_rules(unanchored_in_cone, strlen(unanchored_in_cone), true, false, "root.txt"));

    const char *orphan_neg_cone = "/*\n!/*/\n!/api/*/\n/api/sub/\n";
    assert(cleft_sparse_match_rules(orphan_neg_cone, strlen(orphan_neg_cone), true, false, "api/sub/a.txt"));
    assert(!cleft_sparse_match_rules(orphan_neg_cone, strlen(orphan_neg_cone), true, false, "api/other/a.txt"));
    assert(!cleft_sparse_match_rules(orphan_neg_cone, strlen(orphan_neg_cone), true, false, "api/top.txt"));

    const char *escaped_cone = "/*\n!/*/\n/a\\*b/\n!/a\\*b/*/\n";
    assert(cleft_sparse_match_rules(escaped_cone, strlen(escaped_cone), true, false, "a*b/top.txt"));
    assert(!cleft_sparse_match_rules(escaped_cone, strlen(escaped_cone), true, false, "a*b/sub/x.txt"));

    const char *src_only_cone = "/src/\n";
    assert(cleft_sparse_match_rules(src_only_cone, strlen(src_only_cone), true, false, "Makefile"));
    assert(cleft_sparse_match_rules(src_only_cone, strlen(src_only_cone), true, false, "src/main.c"));
    assert(cleft_sparse_match_rules(src_only_cone, strlen(src_only_cone), true, false, "src/sub/deep.c"));
    assert(!cleft_sparse_match_rules(src_only_cone, strlen(src_only_cone), true, false, "other/x.txt"));

    const char *src_then_neg_root = "/src/\n!/*/\n";
    assert(cleft_sparse_match_rules(src_then_neg_root, strlen(src_then_neg_root), true, false, "Makefile"));
    assert(cleft_sparse_match_rules(src_then_neg_root, strlen(src_then_neg_root), true, false, "src/main.c"));
    assert(!cleft_sparse_match_rules(src_then_neg_root, strlen(src_then_neg_root), true, false, "other/x.txt"));

    assert(cleft_sparse_match_rules("!/*/\n", 5, true, false, "Makefile"));
    assert(!cleft_sparse_match_rules("!/*/\n", 5, true, false, "src/main.c"));
    assert(cleft_sparse_match_rules("/*/\n", 4, true, false, "Makefile"));
    assert(!cleft_sparse_match_rules("/*/\n", 4, true, false, "src/main.c"));

    const char *reordered_cone = "/a/b/\n/a/\n!/a/*/\n";
    assert(cleft_sparse_match_rules(reordered_cone, strlen(reordered_cone), true, false, "Makefile"));
    assert(cleft_sparse_match_rules(reordered_cone, strlen(reordered_cone), true, false, "a/top.txt"));
    assert(cleft_sparse_match_rules(reordered_cone, strlen(reordered_cone), true, false, "a/b/mid.txt"));
    assert(!cleft_sparse_match_rules(reordered_cone, strlen(reordered_cone), true, false, "other/x.txt"));

    const char *repeat_parent_cone = "/a/\n!/a/*/\n/a/\n";
    assert(!cleft_sparse_match_rules(repeat_parent_cone, strlen(repeat_parent_cone), true, false, "Makefile"));
    assert(cleft_sparse_match_rules(repeat_parent_cone, strlen(repeat_parent_cone), true, false, "a/top.txt"));
    assert(!cleft_sparse_match_rules(repeat_parent_cone, strlen(repeat_parent_cone), true, false, "a/b/mid.txt"));

    const char *slash_src_cone = "/\n/src/\n";
    assert(!cleft_sparse_match_rules(slash_src_cone, strlen(slash_src_cone), true, false, "Makefile"));
    assert(cleft_sparse_match_rules(slash_src_cone, strlen(slash_src_cone), true, false, "src/main.c"));

    const char *escaped_only_cone = "/a\\*b/\n";
    assert(cleft_sparse_match_rules(escaped_only_cone, strlen(escaped_only_cone), true, false, "Makefile"));
    assert(cleft_sparse_match_rules(escaped_only_cone, strlen(escaped_only_cone), true, false, "a*b/top.txt"));
    assert(cleft_sparse_match_rules(escaped_only_cone, strlen(escaped_only_cone), true, false, "a*b/sub/x.txt"));
    assert(!cleft_sparse_match_rules(escaped_only_cone, strlen(escaped_only_cone), true, false, "other/x.txt"));

    assert(cleft_sparse_match_rules("/SRC/\n", 6, true, true, "Makefile"));
    assert(cleft_sparse_match_rules("/SRC/\n", 6, true, true, "src/main.c"));
    assert(!cleft_sparse_match_rules("/SRC/\n", 6, true, true, "other/x.txt"));

    cleft_config cfg;
    cleft_plan plan;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.attributes_file, sizeof(cfg.attributes_file), "../checkout.attrs");
    assert(cleft_plan_build(&cfg, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, &plan) == CLEFT_ERR_FALLBACK);

    memset(&cfg, 0, sizeof(cfg));
    assert(setenv("GIT_ATTR_SOURCE", "policy", 1) == 0);
    assert(cleft_plan_build(&cfg, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, &plan) == CLEFT_ERR_FALLBACK);
    assert(unsetenv("GIT_ATTR_SOURCE") == 0);

    static const char *const bad_nosys[] = {"bogus", " ", "1 ", "1a", "0a"};
    for (size_t i = 0; i < sizeof(bad_nosys) / sizeof(bad_nosys[0]); i++) {
        memset(&cfg, 0, sizeof(cfg));
        assert(setenv("GIT_ATTR_NOSYSTEM", bad_nosys[i], 1) == 0);
        assert(cleft_plan_build(&cfg, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, &plan) == CLEFT_ERR_FALLBACK);
    }
    assert(unsetenv("GIT_ATTR_NOSYSTEM") == 0);

    char tmpl[] = "/tmp/cleft-unit-nosys-XXXXXX";
    char *tdir = mkdtemp(tmpl);
    assert(tdir != NULL);
    char objdir[CLEFT_PATH_MAX];
    char objpath[CLEFT_PATH_MAX];
    assert(cleft_path_join(objdir, sizeof(objdir), tdir, "objects/4b") == CLEFT_OK);
    assert(cleft_mkdir_p(objdir, 0755) == CLEFT_OK);
    static const uint8_t z_empty_tree[] = {
        0x78, 0x9c, 0x2b, 0x29, 0x4a, 0x4d, 0x55, 0x30, 0x60, 0x00, 0x00, 0x0a, 0x2c, 0x02, 0x01
    };
    assert(cleft_path_join(objpath, sizeof(objpath), objdir, "825dc642cb6eb9a060e54bf8d69288fbee4904") == CLEFT_OK);
    assert(cleft_write_file_atomic(objpath, z_empty_tree, sizeof(z_empty_tree), 0644) == CLEFT_OK);
    cleft_odb odb;
    assert(cleft_odb_open(&odb, tdir, CLEFT_HASH_SHA1) == CLEFT_OK);
    cleft_oid empty_tree;
    assert(cleft_oid_from_hex("4b825dc642cb6eb9a060e54bf8d69288fbee4904", 40, CLEFT_HASH_SHA1, &empty_tree) == CLEFT_OK);

    static const char *const valid_nosys[] = {"", "0", "false", "no", "off", "1", "true", "yes", "on", "2", "-1", " 1", "0x0", "0x1", "1k"};
    for (size_t i = 0; i < sizeof(valid_nosys) / sizeof(valid_nosys[0]); i++) {
        memset(&cfg, 0, sizeof(cfg));
        assert(setenv("GIT_ATTR_NOSYSTEM", valid_nosys[i], 1) == 0);
        assert(cleft_plan_build(&cfg, &odb, tdir, tdir, tdir, NULL, &empty_tree, &empty_tree, NULL, 0, &plan) == CLEFT_OK);
        cleft_plan_free(&plan);
    }
    assert(unsetenv("GIT_ATTR_NOSYSTEM") == 0);
    cleft_odb_close(&odb);
    (void)cleft_rm_rf(tdir);

    g_passed += 14;
}

static void test_attr_blob_rules(void) {
    const char *next_attrs = "* text=auto eol=lf\n";
    assert(cleft_attr_blob_rules((const uint8_t *)next_attrs, strlen(next_attrs), false) == CLEFT_ATTR_RULE_TEXT_CLEAN);
    assert(cleft_attr_blob_rules((const uint8_t *)next_attrs, strlen(next_attrs), true) == CLEFT_ATTR_RULE_CHECKOUT);

    const char *text_only = "*.txt text\n*.sh eol=lf\n*.cmd crlf=input\n";
    assert(cleft_attr_blob_rules((const uint8_t *)text_only, strlen(text_only), false) == CLEFT_ATTR_RULE_TEXT_CLEAN);
    assert((cleft_attr_blob_rules((const uint8_t *)text_only, strlen(text_only), true) & CLEFT_ATTR_RULE_CHECKOUT) != 0u);

    const char *mixed = "* text=auto eol=lf\n*.bin filter=lfs\n";
    assert((cleft_attr_blob_rules((const uint8_t *)mixed, strlen(mixed), false) & CLEFT_ATTR_RULE_CHECKOUT) != 0u);

    const char *crlf_eol = "*.bat eol=crlf\n";
    assert((cleft_attr_blob_rules((const uint8_t *)crlf_eol, strlen(crlf_eol), false) & CLEFT_ATTR_RULE_CHECKOUT) != 0u);

    const char *ident_attr = "*.txt ident\n";
    assert((cleft_attr_blob_rules((const uint8_t *)ident_attr, strlen(ident_attr), false) & CLEFT_ATTR_RULE_CHECKOUT) != 0u);

    const char *wte_attr = "*.txt working-tree-encoding=UTF-16\n";
    assert((cleft_attr_blob_rules((const uint8_t *)wte_attr, strlen(wte_attr), false) & CLEFT_ATTR_RULE_CHECKOUT) != 0u);

    const char *macro_attr = "[attr]custom ident\n*.txt custom\n";
    assert((cleft_attr_blob_rules((const uint8_t *)macro_attr, strlen(macro_attr), false) & CLEFT_ATTR_RULE_CHECKOUT) != 0u);

    const char *noop_attr = "# comment\n*.png binary\n*.bin -text !eol -crlf\n";
    assert(cleft_attr_blob_rules((const uint8_t *)noop_attr, strlen(noop_attr), false) == 0u);
    assert(cleft_attr_blob_rules((const uint8_t *)noop_attr, strlen(noop_attr), true) == 0u);
    g_passed += 4;
}

static void test_system_attr_prefix(void) {
    char tmpl[] = "/tmp/cleft-unit-sysattr-XXXXXX";
    char *tdir = mkdtemp(tmpl);
    assert(tdir != NULL);

    char p1[CLEFT_PATH_MAX];
    char p2[CLEFT_PATH_MAX];
    char p3[CLEFT_PATH_MAX];
    char prefix_bin[CLEFT_PATH_MAX];
    char link_bin[CLEFT_PATH_MAX];

    assert(cleft_path_join(p1, sizeof(p1), tdir, "repo/objects/aa") == CLEFT_OK);
    assert(cleft_mkdir_p(p1, 0755) == CLEFT_OK);
    static const uint8_t z_hello_tree[] = {
        0x78, 0x9c, 0x2b, 0x29, 0x4a, 0x4d, 0x55, 0x30, 0x36, 0x67, 0x30, 0x34, 0x30, 0x30,
        0x33, 0x31, 0x51, 0xc8, 0x48, 0xcd, 0xc9, 0xc9, 0xd7, 0x2b, 0xa9, 0x28, 0x61, 0x38,
        0xc7, 0x68, 0xa6, 0xca, 0xcc, 0xbd, 0xe2, 0xf6, 0x4a, 0xb6, 0xef, 0x61, 0xd3, 0xea,
        0xe7, 0xcd, 0x59, 0x3c, 0xc5, 0xcd, 0x0b, 0x00, 0x3e, 0x89, 0x0f, 0xf9
    };
    assert(cleft_path_join(p2, sizeof(p2), p1, "a96ced2d9a1c8e72c56b253a0e2fe78393feb7") == CLEFT_OK);
    assert(cleft_write_file_atomic(p2, z_hello_tree, sizeof(z_hello_tree), 0644) == CLEFT_OK);

    assert(cleft_path_join(prefix_bin, sizeof(prefix_bin), tdir, "prefix/bin") == CLEFT_OK);
    assert(cleft_mkdir_p(prefix_bin, 0755) == CLEFT_OK);
    assert(cleft_path_join(p1, sizeof(p1), tdir, "prefix/etc") == CLEFT_OK);
    assert(cleft_mkdir_p(p1, 0755) == CLEFT_OK);
    assert(cleft_path_join(link_bin, sizeof(link_bin), tdir, "linkbin") == CLEFT_OK);
    assert(cleft_mkdir_p(link_bin, 0755) == CLEFT_OK);

    const char *fake_git = "#!/bin/sh\nprintf 'hello.txt\\000eol\\000crlf\\000'\n";
    assert(cleft_path_join(p2, sizeof(p2), prefix_bin, "git") == CLEFT_OK);
    assert(cleft_write_file_atomic(p2, fake_git, strlen(fake_git), 0755) == CLEFT_OK);
    assert(cleft_path_join(p3, sizeof(p3), link_bin, "git") == CLEFT_OK);
    assert(symlink(p2, p3) == 0);

    const char *sys_attrs = "*.txt eol=crlf\n";
    assert(cleft_path_join(p2, sizeof(p2), p1, "gitattributes") == CLEFT_OK);
    assert(cleft_write_file_atomic(p2, sys_attrs, strlen(sys_attrs), 0644) == CLEFT_OK);

    assert(cleft_path_join(p1, sizeof(p1), tdir, "repo") == CLEFT_OK);
    cleft_odb odb;
    assert(cleft_odb_open(&odb, p1, CLEFT_HASH_SHA1) == CLEFT_OK);
    cleft_oid tree_oid;
    assert(cleft_oid_from_hex("aaa96ced2d9a1c8e72c56b253a0e2fe78393feb7", 40, CLEFT_HASH_SHA1, &tree_oid) == CLEFT_OK);

    const char *orig_path_env = getenv("PATH");
    char *saved_path = orig_path_env != NULL ? strdup(orig_path_env) : NULL;
    const char *orig_nosys_env = getenv("GIT_ATTR_NOSYSTEM");
    char *saved_nosys = orig_nosys_env != NULL ? strdup(orig_nosys_env) : NULL;
    assert(unsetenv("GIT_ATTR_NOSYSTEM") == 0);

    cleft_config cfg;
    cleft_plan plan;

    assert(setenv("PATH", prefix_bin, 1) == 0);
    memset(&cfg, 0, sizeof(cfg));
    assert(cleft_plan_build(&cfg, &odb, p1, p1, p1, NULL, &tree_oid, &tree_oid, NULL, 0, &plan) == CLEFT_OK);
    assert(plan.count == 1 && plan.attr_checkout_count == 1 && plan.entries[0].action == CLEFT_ACT_ATTR_CHECKOUT);
    cleft_plan_free(&plan);

    assert(setenv("PATH", link_bin, 1) == 0);
    memset(&cfg, 0, sizeof(cfg));
    assert(cleft_plan_build(&cfg, &odb, p1, p1, p1, NULL, &tree_oid, &tree_oid, NULL, 0, &plan) == CLEFT_OK);
    assert(plan.count == 1 && plan.attr_checkout_count == 1 && plan.entries[0].action == CLEFT_ACT_ATTR_CHECKOUT);
    cleft_plan_free(&plan);

    char core_bin[CLEFT_PATH_MAX];
    char lib_core_bin[CLEFT_PATH_MAX];
    assert(cleft_path_join(core_bin, sizeof(core_bin), tdir, "prefix/libexec/git-core") == CLEFT_OK);
    assert(cleft_mkdir_p(core_bin, 0755) == CLEFT_OK);
    assert(cleft_path_join(p2, sizeof(p2), core_bin, "git") == CLEFT_OK);
    assert(cleft_write_file_atomic(p2, fake_git, strlen(fake_git), 0755) == CLEFT_OK);
    assert(setenv("PATH", core_bin, 1) == 0);
    memset(&cfg, 0, sizeof(cfg));
    assert(cleft_plan_build(&cfg, &odb, p1, p1, p1, NULL, &tree_oid, &tree_oid, NULL, 0, &plan) == CLEFT_OK);
    assert(plan.count == 1 && plan.attr_checkout_count == 1 && plan.entries[0].action == CLEFT_ACT_ATTR_CHECKOUT);
    cleft_plan_free(&plan);

    assert(cleft_path_join(lib_core_bin, sizeof(lib_core_bin), tdir, "prefix/lib/git-core") == CLEFT_OK);
    assert(cleft_mkdir_p(lib_core_bin, 0755) == CLEFT_OK);
    assert(cleft_path_join(p2, sizeof(p2), lib_core_bin, "git") == CLEFT_OK);
    assert(cleft_write_file_atomic(p2, fake_git, strlen(fake_git), 0755) == CLEFT_OK);
    assert(setenv("PATH", lib_core_bin, 1) == 0);
    memset(&cfg, 0, sizeof(cfg));
    assert(cleft_plan_build(&cfg, &odb, p1, p1, p1, NULL, &tree_oid, &tree_oid, NULL, 0, &plan) == CLEFT_OK);
    assert(plan.count == 1 && plan.attr_checkout_count == 1 && plan.entries[0].action == CLEFT_ACT_ATTR_CHECKOUT);
    cleft_plan_free(&plan);

    char cellar_core[CLEFT_PATH_MAX];
    char cellar_path[CLEFT_PATH_MAX * 2];
    assert(cleft_path_join(cellar_core, sizeof(cellar_core), tdir, "prefix/Cellar/git/2.49.0/libexec/git-core") == CLEFT_OK);
    assert(cleft_mkdir_p(cellar_core, 0755) == CLEFT_OK);
    assert(cleft_path_join(p2, sizeof(p2), cellar_core, "git") == CLEFT_OK);
    assert(cleft_write_file_atomic(p2, fake_git, strlen(fake_git), 0755) == CLEFT_OK);
    snprintf(cellar_path, sizeof(cellar_path), "%s:%s", cellar_core, prefix_bin);
    assert(setenv("PATH", cellar_path, 1) == 0);
    memset(&cfg, 0, sizeof(cfg));
    assert(cleft_plan_build(&cfg, &odb, p1, p1, p1, NULL, &tree_oid, &tree_oid, NULL, 0, &plan) == CLEFT_OK);
    assert(plan.count == 1 && plan.attr_checkout_count == 1 && plan.entries[0].action == CLEFT_ACT_ATTR_CHECKOUT);
    cleft_plan_free(&plan);

    assert(setenv("GIT_ATTR_NOSYSTEM", "1", 1) == 0);
    memset(&cfg, 0, sizeof(cfg));
    assert(cleft_plan_build(&cfg, &odb, p1, p1, p1, NULL, &tree_oid, &tree_oid, NULL, 0, &plan) == CLEFT_OK);
    assert(plan.count == 1 && plan.attr_checkout_count == 0 && plan.entries[0].action == CLEFT_ACT_MATERIALIZE);
    cleft_plan_free(&plan);

    if (saved_path != NULL) {
        assert(setenv("PATH", saved_path, 1) == 0);
        free(saved_path);
    } else {
        assert(unsetenv("PATH") == 0);
    }
    if (saved_nosys != NULL) {
        assert(setenv("GIT_ATTR_NOSYSTEM", saved_nosys, 1) == 0);
        free(saved_nosys);
    } else {
        assert(unsetenv("GIT_ATTR_NOSYSTEM") == 0);
    }

    cleft_odb_close(&odb);
    (void)cleft_rm_rf(tdir);
    g_passed += 3;
}

static void test_inflate_zero_byte(void) {
    static const uint8_t z_empty[] = {
        0x78, 0x9c, 0x03, 0x00, 0x00, 0x00, 0x00, 0x01
    };
    uint8_t *out = NULL;
    size_t len = 99;
    size_t consumed = 0;
    assert(cleft_zlib_inflate(z_empty, sizeof(z_empty), &out, &len, 0, &consumed) == CLEFT_OK);
    assert(len == 0);
    assert(consumed == sizeof(z_empty));
    free(out);
    g_passed++;
}

static void test_odb_replace_alternates_v1_idx(void) {
    char tmpl[] = "/tmp/cleft-unit-odb-XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);

    char p1[CLEFT_PATH_MAX];
    char p2[CLEFT_PATH_MAX];
    char p3[CLEFT_PATH_MAX];
    assert(cleft_path_join(p1, sizeof(p1), dir, "base /objects/pack") == CLEFT_OK);
    assert(cleft_mkdir_p(p1, 0755) == CLEFT_OK);

    static const uint8_t z_hello[] = {
        0x78, 0x9c, 0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0xe7, 0x02, 0x00, 0x08, 0x4b, 0x02, 0x1f
    };
    uint8_t pack_buf[12 + 1 + sizeof(z_hello) + 20];
    memcpy(pack_buf, "PACK", 4);
    cleft_put_be32(pack_buf + 4, 2u);
    cleft_put_be32(pack_buf + 8, 1u);
    pack_buf[12] = (uint8_t)((3u << 4) | 6u);
    memcpy(pack_buf + 13, z_hello, sizeof(z_hello));
    cleft_oid pack_sum;
    assert(cleft_hash_buffer(CLEFT_HASH_SHA1, pack_buf, 13 + sizeof(z_hello), &pack_sum) == CLEFT_OK);
    memcpy(pack_buf + 13 + sizeof(z_hello), pack_sum.bytes, 20);

    cleft_oid hello_oid;
    assert(cleft_hash_git_object(CLEFT_HASH_SHA1, "blob", "hello\n", 6, false, &hello_oid) == CLEFT_OK);

    uint8_t idx_buf[256 * 4 + 24 + 40];
    memset(idx_buf, 0, sizeof(idx_buf));
    for (size_t i = hello_oid.bytes[0]; i < 256; i++) {
        cleft_put_be32(idx_buf + i * 4, 1u);
    }
    cleft_put_be32(idx_buf + 256 * 4, 12u);
    memcpy(idx_buf + 256 * 4 + 4, hello_oid.bytes, 20);
    memcpy(idx_buf + 256 * 4 + 24, pack_sum.bytes, 20);
    cleft_oid idx_sum;
    assert(cleft_hash_buffer(CLEFT_HASH_SHA1, idx_buf, 256 * 4 + 24 + 20, &idx_sum) == CLEFT_OK);
    memcpy(idx_buf + 256 * 4 + 24 + 20, idx_sum.bytes, 20);

    assert(cleft_path_join(p2, sizeof(p2), p1, "pack-v1.pack") == CLEFT_OK);
    assert(cleft_write_file_atomic(p2, pack_buf, sizeof(pack_buf), 0644) == CLEFT_OK);
    assert(cleft_path_join(p2, sizeof(p2), p1, "pack-v1.idx") == CLEFT_OK);
    assert(cleft_write_file_atomic(p2, idx_buf, sizeof(idx_buf), 0644) == CLEFT_OK);

    assert(cleft_path_join(p1, sizeof(p1), dir, "mid/objects/info") == CLEFT_OK);
    assert(cleft_mkdir_p(p1, 0755) == CLEFT_OK);
    assert(cleft_path_join(p2, sizeof(p2), dir, "base /objects") == CLEFT_OK);
    char alt_line[CLEFT_PATH_MAX + 8];
    snprintf(alt_line, sizeof(alt_line), "\"%s\"\n", p2);
    assert(cleft_path_join(p3, sizeof(p3), p1, "alternates") == CLEFT_OK);
    assert(cleft_write_file_atomic(p3, alt_line, strlen(alt_line), 0644) == CLEFT_OK);

    assert(cleft_path_join(p1, sizeof(p1), dir, "leaf/objects/info") == CLEFT_OK);
    assert(cleft_mkdir_p(p1, 0755) == CLEFT_OK);
    assert(cleft_path_join(p2, sizeof(p2), dir, "mid/objects") == CLEFT_OK);
    snprintf(alt_line, sizeof(alt_line), "%s\n", p2);
    assert(cleft_path_join(p3, sizeof(p3), p1, "alternates") == CLEFT_OK);
    assert(cleft_write_file_atomic(p3, alt_line, strlen(alt_line), 0644) == CLEFT_OK);

    assert(cleft_path_join(p1, sizeof(p1), dir, "leaf") == CLEFT_OK);
    cleft_odb odb;
    assert(cleft_odb_open(&odb, p1, CLEFT_HASH_SHA1) == CLEFT_OK);
    cleft_obj_type otype = CLEFT_OBJ_NONE;
    uint8_t *data = NULL;
    size_t dlen = 0;
    assert(cleft_odb_read(&odb, &hello_oid, &otype, &data, &dlen) == CLEFT_OK);
    assert(otype == CLEFT_OBJ_BLOB);
    assert(dlen == 6 && memcmp(data, "hello\n", 6) == 0);
    free(data);
    cleft_odb_close(&odb);

    assert(cleft_path_join(p2, sizeof(p2), p1, "refs/replace") == CLEFT_OK);
    assert(cleft_mkdir_p(p2, 0755) == CLEFT_OK);
    assert(cleft_path_join(p3, sizeof(p3), p2, "0000000000000000000000000000000000000001") == CLEFT_OK);
    assert(cleft_write_file_atomic(p3, "0000000000000000000000000000000000000002\n", 41, 0644) == CLEFT_OK);
    assert(cleft_odb_open(&odb, p1, CLEFT_HASH_SHA1) == CLEFT_ERR_UNSUPPORTED);

    assert(setenv("GIT_NO_REPLACE_OBJECTS", "1", 1) == 0);
    assert(cleft_odb_open(&odb, p1, CLEFT_HASH_SHA1) == CLEFT_OK);
    cleft_odb_close(&odb);
    assert(unsetenv("GIT_NO_REPLACE_OBJECTS") == 0);

    (void)unlink(p3);
    assert(cleft_path_join(p3, sizeof(p3), p1, "packed-refs") == CLEFT_OK);
    const char *packed = "# pack-refs with: peeled\n0000000000000000000000000000000000000002 refs/replace/0000000000000000000000000000000000000001\n";
    assert(cleft_write_file_atomic(p3, packed, strlen(packed), 0644) == CLEFT_OK);
    assert(cleft_odb_open(&odb, p1, CLEFT_HASH_SHA1) == CLEFT_ERR_UNSUPPORTED);

    (void)cleft_rm_rf(dir);
    g_passed += 4;
}

static void make_dedupe_index_entry(
    cleft_index_entry *e,
    const char *wt_root,
    const char *rel,
    uint32_t mode,
    const cleft_oid *oid
) {
    char full[CLEFT_PATH_MAX];
    assert(cleft_path_join(full, sizeof(full), wt_root, rel) == CLEFT_OK);
    struct stat st;
    assert(lstat(full, &st) == 0);
    memset(e, 0, sizeof(*e));
    cleft_index_entry_set_stat(e, &st);
    e->mode = mode;
    e->oid = *oid;
    e->path = rel;
    e->path_len = (uint32_t)strlen(rel);
}

static void set_file_mtime_sec(const char *file_path, time_t sec) {
    struct timespec ts[2];
    ts[0].tv_sec = sec;
    ts[0].tv_nsec = 0;
    ts[1].tv_sec = sec;
    ts[1].tv_nsec = 0;
    assert(utimensat(AT_FDCWD, file_path, ts, AT_SYMLINK_NOFOLLOW) == 0);
}

static void test_dedupe_dry_run_and_guards(void) {
    char tmpl[] = "/tmp/cleft-unit-dedupe-XXXXXX";
    char *base = mkdtemp(tmpl);
    assert(base != NULL);

    cleft_dedupe_opts opts;
    memset(&opts, 0, sizeof(opts));
    cleft_dedupe_report rep;
    char err[256];
    assert(cleft_dedupe_run(base, &opts, &rep, err, sizeof(err)) == 128);
    assert(strstr(err, "not a git repository") != NULL);

    char repo[CLEFT_PATH_MAX];
    char wt2[CLEFT_PATH_MAX];
    char git_dir[CLEFT_PATH_MAX];
    char wt2_admin[CLEFT_PATH_MAX];
    char p1[CLEFT_PATH_MAX];
    char p2[CLEFT_PATH_MAX];
    assert(cleft_path_join(repo, sizeof(repo), base, "repo") == CLEFT_OK);
    assert(cleft_path_join(wt2, sizeof(wt2), base, "wt2") == CLEFT_OK);
    assert(cleft_path_join(git_dir, sizeof(git_dir), repo, ".git") == CLEFT_OK);
    assert(cleft_path_join(wt2_admin, sizeof(wt2_admin), git_dir, "worktrees/wt2") == CLEFT_OK);
    assert(cleft_mkdir_p(wt2_admin, 0755) == CLEFT_OK);
    assert(cleft_mkdir_p(wt2, 0755) == CLEFT_OK);
    assert(cleft_path_join(p1, sizeof(p1), git_dir, "objects") == CLEFT_OK);
    assert(cleft_mkdir_p(p1, 0755) == CLEFT_OK);
    assert(cleft_path_join(p1, sizeof(p1), git_dir, "refs") == CLEFT_OK);
    assert(cleft_mkdir_p(p1, 0755) == CLEFT_OK);

    assert(cleft_path_join(p1, sizeof(p1), git_dir, "HEAD") == CLEFT_OK);
    assert(cleft_write_file_atomic(p1, "ref: refs/heads/main\n", 21, 0644) == CLEFT_OK);
    const char *cfg_txt = "[core]\n\trepositoryformatversion = 0\n\tbare = false\n\ttrustCtime = false\n";
    assert(cleft_path_join(p1, sizeof(p1), git_dir, "config") == CLEFT_OK);
    assert(cleft_write_file_atomic(p1, cfg_txt, strlen(cfg_txt), 0644) == CLEFT_OK);
    assert(cleft_path_join(p1, sizeof(p1), wt2_admin, "HEAD") == CLEFT_OK);
    assert(cleft_write_file_atomic(p1, "ref: refs/heads/wt2\n", 20, 0644) == CLEFT_OK);
    assert(cleft_path_join(p1, sizeof(p1), wt2_admin, "commondir") == CLEFT_OK);
    assert(cleft_write_file_atomic(p1, "../..\n", 6, 0644) == CLEFT_OK);

    char wt2_dotgit[CLEFT_PATH_MAX];
    assert(cleft_path_join(wt2_dotgit, sizeof(wt2_dotgit), wt2, ".git") == CLEFT_OK);
    char line[CLEFT_PATH_MAX + 16];
    snprintf(line, sizeof(line), "gitdir: %s\n", wt2_admin);
    assert(cleft_write_file_atomic(wt2_dotgit, line, strlen(line), 0644) == CLEFT_OK);
    snprintf(line, sizeof(line), "%s\n", wt2_dotgit);
    assert(cleft_path_join(p1, sizeof(p1), wt2_admin, "gitdir") == CLEFT_OK);
    assert(cleft_write_file_atomic(p1, line, strlen(line), 0644) == CLEFT_OK);

    uint8_t buf_a[8192];
    uint8_t buf_b[4096];
    uint8_t buf_c[4096];
    uint8_t buf_d[4096];
    uint8_t buf_e[4096];
    memset(buf_a, 'A', sizeof(buf_a));
    memset(buf_b, 'B', sizeof(buf_b));
    memset(buf_c, 'C', sizeof(buf_c));
    memset(buf_d, 'D', sizeof(buf_d));
    memset(buf_e, 'E', sizeof(buf_e));

    cleft_oid oid_a, oid_b, oid_c, oid_d, oid_e, oid_empty, oid_sym;
    assert(cleft_hash_git_object(CLEFT_HASH_SHA1, "blob", buf_a, sizeof(buf_a), false, &oid_a) == CLEFT_OK);
    assert(cleft_hash_git_object(CLEFT_HASH_SHA1, "blob", buf_b, sizeof(buf_b), false, &oid_b) == CLEFT_OK);
    assert(cleft_hash_git_object(CLEFT_HASH_SHA1, "blob", buf_c, sizeof(buf_c), false, &oid_c) == CLEFT_OK);
    assert(cleft_hash_git_object(CLEFT_HASH_SHA1, "blob", buf_d, sizeof(buf_d), false, &oid_d) == CLEFT_OK);
    assert(cleft_hash_git_object(CLEFT_HASH_SHA1, "blob", buf_e, sizeof(buf_e), false, &oid_e) == CLEFT_OK);
    assert(cleft_hash_git_object(CLEFT_HASH_SHA1, "blob", "", 0, false, &oid_empty) == CLEFT_OK);
    assert(cleft_hash_git_object(CLEFT_HASH_SHA1, "blob", "dup.bin", 7, false, &oid_sym) == CLEFT_OK);

    time_t now_t = time(NULL);
    time_t old_t = now_t - 60;
    time_t idx_t = now_t + 60;
    const char *wts_arr[2] = {repo, wt2};
    for (size_t w = 0; w < 2; w++) {
        assert(cleft_path_join(p1, sizeof(p1), wts_arr[w], "dirty.bin") == CLEFT_OK);
        assert(cleft_write_file_atomic(p1, buf_b, sizeof(buf_b), 0644) == CLEFT_OK);
        set_file_mtime_sec(p1, old_t);

        assert(cleft_path_join(p1, sizeof(p1), wts_arr[w], "dup.bin") == CLEFT_OK);
        assert(cleft_write_file_atomic(p1, buf_a, sizeof(buf_a), 0644) == CLEFT_OK);
        set_file_mtime_sec(p1, old_t);

        if (w == 0) {
            assert(cleft_path_join(p1, sizeof(p1), wts_arr[w], "dup_intra.bin") == CLEFT_OK);
            assert(cleft_write_file_atomic(p1, buf_a, sizeof(buf_a), 0644) == CLEFT_OK);
            set_file_mtime_sec(p1, old_t);
        }

        assert(cleft_path_join(p1, sizeof(p1), wts_arr[w], "empty.txt") == CLEFT_OK);
        assert(cleft_write_file_atomic(p1, "", 0, 0644) == CLEFT_OK);
        set_file_mtime_sec(p1, old_t);

        assert(cleft_path_join(p1, sizeof(p1), wts_arr[w], "hard.bin") == CLEFT_OK);
        assert(cleft_write_file_atomic(p1, buf_c, sizeof(buf_c), 0644) == CLEFT_OK);
        set_file_mtime_sec(p1, old_t);

        assert(cleft_path_join(p1, sizeof(p1), wts_arr[w], "racy.bin") == CLEFT_OK);
        assert(cleft_write_file_atomic(p1, buf_d, sizeof(buf_d), 0644) == CLEFT_OK);
        set_file_mtime_sec(p1, old_t);

        assert(cleft_path_join(p1, sizeof(p1), wts_arr[w], "sym.lnk") == CLEFT_OK);
        assert(symlink("dup.bin", p1) == 0);

        assert(cleft_path_join(p1, sizeof(p1), wts_arr[w], "tampered.bin") == CLEFT_OK);
        assert(cleft_write_file_atomic(p1, buf_e, sizeof(buf_e), 0644) == CLEFT_OK);
        set_file_mtime_sec(p1, old_t);
    }

    cleft_index_entry e1[8];
    make_dedupe_index_entry(&e1[0], repo, "dirty.bin", 0100644u, &oid_b);
    make_dedupe_index_entry(&e1[1], repo, "dup.bin", 0100644u, &oid_a);
    make_dedupe_index_entry(&e1[2], repo, "dup_intra.bin", 0100644u, &oid_a);
    make_dedupe_index_entry(&e1[3], repo, "empty.txt", 0100644u, &oid_empty);
    make_dedupe_index_entry(&e1[4], repo, "hard.bin", 0100644u, &oid_c);
    make_dedupe_index_entry(&e1[5], repo, "racy.bin", 0100644u, &oid_d);
    make_dedupe_index_entry(&e1[6], repo, "sym.lnk", 0120000u, &oid_sym);
    make_dedupe_index_entry(&e1[7], repo, "tampered.bin", 0100644u, &oid_e);
    assert(cleft_path_join(p1, sizeof(p1), git_dir, "index") == CLEFT_OK);
    assert(cleft_index_write(p1, 4, CLEFT_HASH_SHA1, e1, 8, false) == CLEFT_OK);
    set_file_mtime_sec(p1, idx_t);

    cleft_index_entry e2[7];
    make_dedupe_index_entry(&e2[0], wt2, "dirty.bin", 0100644u, &oid_b);
    make_dedupe_index_entry(&e2[1], wt2, "dup.bin", 0100644u, &oid_a);
    make_dedupe_index_entry(&e2[2], wt2, "empty.txt", 0100644u, &oid_empty);
    make_dedupe_index_entry(&e2[3], wt2, "hard.bin", 0100644u, &oid_c);
    make_dedupe_index_entry(&e2[4], wt2, "racy.bin", 0100644u, &oid_d);
    make_dedupe_index_entry(&e2[5], wt2, "sym.lnk", 0120000u, &oid_sym);
    make_dedupe_index_entry(&e2[6], wt2, "tampered.bin", 0100644u, &oid_e);
    e2[4].mtime_sec = (uint32_t)(idx_t);
    e2[4].mtime_nsec = 0;
    assert(cleft_path_join(p2, sizeof(p2), wt2_admin, "index") == CLEFT_OK);
    assert(cleft_index_write(p2, 4, CLEFT_HASH_SHA1, e2, 7, false) == CLEFT_OK);
    set_file_mtime_sec(p2, idx_t);

    assert(cleft_path_join(p1, sizeof(p1), wt2, "racy.bin") == CLEFT_OK);
    set_file_mtime_sec(p1, idx_t);

    assert(cleft_path_join(p1, sizeof(p1), wt2, "dirty.bin") == CLEFT_OK);
    assert(cleft_write_file_atomic(p1, "modified", 8, 0644) == CLEFT_OK);

    assert(cleft_path_join(p1, sizeof(p1), wt2, "hard.bin") == CLEFT_OK);
    assert(cleft_path_join(p2, sizeof(p2), base, "hard_extra") == CLEFT_OK);
    assert(link(p1, p2) == 0);

    assert(cleft_path_join(p1, sizeof(p1), wt2, "tampered.bin") == CLEFT_OK);
    int tfd = open(p1, O_WRONLY);
    assert(tfd >= 0);
    uint8_t flip = 'Z';
    assert(pwrite(tfd, &flip, 1, 2048) == 1);
    close(tfd);
    set_file_mtime_sec(p1, old_t);

    assert(cleft_dedupe_run(repo, &opts, &rep, err, sizeof(err)) == 0);
    assert(rep.worktrees_scanned == 2);
    assert(rep.files_scanned == 15);
    assert(rep.candidate_files == 2);
    assert(rep.deduped_files == 0);
    assert(rep.reclaimable_bytes == 16384);
    assert(rep.reclaimed_bytes == 0);
    assert(rep.skipped_already_shared == 0);
    assert(rep.skipped_dirty == 3);
    assert(rep.skipped_other == 5);

    opts.apply = true;
    if (!rep.cow_supported) {
        assert(cleft_dedupe_run(repo, &opts, &rep, err, sizeof(err)) == 128);
        assert(strstr(err, "not supported") != NULL);
    } else {
        assert(cleft_dedupe_run(repo, &opts, &rep, err, sizeof(err)) == 0);
        assert(rep.candidate_files == 2);
        assert(rep.deduped_files == 2);
        assert(rep.reclaimed_bytes == 16384);

        opts.apply = false;
        assert(cleft_dedupe_run(repo, &opts, &rep, err, sizeof(err)) == 0);
        assert(rep.candidate_files == 0);
        assert(rep.reclaimable_bytes == 0);
        assert(rep.skipped_already_shared == 2);
    }

    (void)cleft_rm_rf(base);
    g_passed += 5;
}

static void test_gc_parse_duration(void) {
    uint64_t secs = 999u;

    assert(cleft_parse_duration("0", &secs) == CLEFT_OK);
    assert(secs == 0u);
    assert(cleft_parse_duration("0s", &secs) == CLEFT_OK);
    assert(secs == 0u);
    assert(cleft_parse_duration("0m", &secs) == CLEFT_OK);
    assert(secs == 0u);
    assert(cleft_parse_duration("0h", &secs) == CLEFT_OK);
    assert(secs == 0u);
    assert(cleft_parse_duration("0d", &secs) == CLEFT_OK);
    assert(secs == 0u);
    assert(cleft_parse_duration("0w", &secs) == CLEFT_OK);
    assert(secs == 0u);

    assert(cleft_parse_duration("1s", &secs) == CLEFT_OK);
    assert(secs == 1u);
    assert(cleft_parse_duration("45s", &secs) == CLEFT_OK);
    assert(secs == 45u);
    assert(cleft_parse_duration("1m", &secs) == CLEFT_OK);
    assert(secs == 60u);
    assert(cleft_parse_duration("30m", &secs) == CLEFT_OK);
    assert(secs == 1800u);
    assert(cleft_parse_duration("1h", &secs) == CLEFT_OK);
    assert(secs == 3600u);
    assert(cleft_parse_duration("24h", &secs) == CLEFT_OK);
    assert(secs == 86400u);
    assert(cleft_parse_duration("1d", &secs) == CLEFT_OK);
    assert(secs == 86400u);
    assert(cleft_parse_duration("7d", &secs) == CLEFT_OK);
    assert(secs == 604800u);
    assert(cleft_parse_duration("1w", &secs) == CLEFT_OK);
    assert(secs == 604800u);
    assert(cleft_parse_duration("2w", &secs) == CLEFT_OK);
    assert(secs == 1209600u);
    assert(cleft_parse_duration("365d", &secs) == CLEFT_OK);
    assert(secs == 31536000u);
    assert(cleft_parse_duration("18446744073709551615s", &secs) == CLEFT_OK);
    assert(secs == UINT64_MAX);
    assert(cleft_parse_duration("307445734561825860m", &secs) == CLEFT_OK);
    assert(secs == 307445734561825860ULL * 60ULL);
    assert(cleft_parse_duration("30500568904943w", &secs) == CLEFT_OK);
    assert(secs == 30500568904943ULL * 604800ULL);
    g_passed += 20;

    static const char *const k_invalid_durations[] = {
        NULL,
        "",
        " ",
        " 10s",
        "10s ",
        "-0",
        "-1s",
        "-24h",
        "10",
        "86400",
        "s",
        "m",
        "h",
        "d",
        "w",
        "10x",
        "10y",
        "10ms",
        "10sec",
        "10min",
        "10hr",
        "10days",
        "1h2m",
        "10s1",
        "1.5h",
        "abc",
        "18446744073709551616s",
        "99999999999999999999999s",
        "307445734561825861m",
        "5124095576030432h",
        "213503982334602d",
        "30500568904944w"
    };
    for (size_t i = 0; i < sizeof(k_invalid_durations) / sizeof(k_invalid_durations[0]); i++) {
        assert(cleft_parse_duration(k_invalid_durations[i], &secs) != CLEFT_OK);
        g_passed++;
    }
}

static void test_gc_attic_id_is_valid(void) {
    static const char *const k_valid_ids[] = {
        "20261206T231500Z-feat-auth",
        "20261206T000000Z-wt_1",
        "20261206T123456Z-v1.2",
        "20261206T231500Z-my-branch.v2_rc1",
        "snap1",
        "a"
    };
    for (size_t i = 0; i < sizeof(k_valid_ids) / sizeof(k_valid_ids[0]); i++) {
        assert(cleft_attic_id_is_valid(k_valid_ids[i]));
        g_passed++;
    }

    static const char *const k_invalid_ids[] = {
        NULL,
        "",
        ".",
        "..",
        ".hidden",
        ".tmp-stage",
        "../escape",
        "..\\escape",
        "foo/bar",
        "foo\\bar",
        "/abs",
        "\\abs",
        "a..b",
        "foo..",
        "has space",
        "has\ttab",
        "has\nnewline",
        "has\rcr",
        "ctrl\x01" "char",
        "del\x7f" "char"
    };
    for (size_t i = 0; i < sizeof(k_invalid_ids) / sizeof(k_invalid_ids[0]); i++) {
        assert(!cleft_attic_id_is_valid(k_invalid_ids[i]));
        g_passed++;
    }
}

int main(void) {
    test_hashes();
    test_sha1_candidates();
    test_sha1_dc_collision();
    test_inflate();
    test_inflate_zero_byte();
    test_path_safety();
    test_index_v4_roundtrip();
    test_index_certifiable_and_nsec();
    test_sparse_rules();
    test_attr_blob_rules();
    test_system_attr_prefix();
    test_odb_replace_alternates_v1_idx();
    test_relpath();
    test_config_auto_include();
    test_gitignore_match();
    test_symlink_containment();
    test_dedupe_dry_run_and_guards();
    test_gc_parse_duration();
    test_gc_attic_id_is_valid();
    printf("test_unit: %d checks passed\n", g_passed);
    return 0;
}
