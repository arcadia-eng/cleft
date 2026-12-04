#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "../src/cleft.h"
#include "../src/config.h"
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
#include <sys/stat.h>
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

    assert(cleft_index_write(idx_path, 4, CLEFT_HASH_SHA1, entries, 4, true) == CLEFT_OK);

    cleft_index read_back;
    assert(cleft_index_read(idx_path, CLEFT_HASH_SHA1, &read_back) == CLEFT_OK);
    assert(read_back.version == 4);
    assert(read_back.count == 4);
    assert(read_back.has_root_tree);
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

int main(void) {
    test_hashes();
    test_inflate();
    test_path_safety();
    test_index_v4_roundtrip();
    test_relpath();
    test_config_auto_include();
    test_gitignore_match();
    test_symlink_containment();
    printf("test_unit: %d checks passed\n", g_passed);
    return 0;
}
