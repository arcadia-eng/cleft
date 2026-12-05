#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "refs.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__clang__)
#define CLEFT_REF_COLD __attribute__((cold, minsize))
#else
#define CLEFT_REF_COLD __attribute__((cold))
#endif

static void trim_right_ws(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
}

static CLEFT_REF_COLD int read_packed_ref(const char *common_dir, cleft_hash_alg alg, const char *refname, cleft_oid *oid_out) {
    char ppath[CLEFT_PATH_MAX];
    if (cleft_path_join(ppath, sizeof(ppath), common_dir, "packed-refs") != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    int rc = cleft_read_entire_file(ppath, &raw, &len);
    if (rc != CLEFT_OK) {
        return CLEFT_ERR_NOTFOUND;
    }
    size_t hexsz = cleft_oid_hexsz(alg);
    size_t rlen = strlen(refname);
    size_t i = 0;
    int found = CLEFT_ERR_NOTFOUND;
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
        if (l == 0 || raw[start] == '#' || raw[start] == '^') {
            continue;
        }
        if (l == hexsz + 1 + rlen &&
            raw[start + hexsz] == ' ' &&
            memcmp(raw + start + hexsz + 1, refname, rlen) == 0) {
            if (cleft_oid_from_hex((const char *)(raw + start), hexsz, alg, oid_out) == CLEFT_OK) {
                found = CLEFT_OK;
                break;
            }
        }
    }
    free(raw);
    return found;
}

static bool is_root_pseudoref(const char *refname) {
    if (refname[0] == '\0') {
        return false;
    }
    for (const char *p = refname; *p != '\0'; p++) {
        if (!((*p >= 'A' && *p <= 'Z') || *p == '_')) {
            return false;
        }
    }
    return true;
}

static CLEFT_REF_COLD int resolve_ref_depth(const char *git_dir, const char *common_dir, cleft_hash_alg alg, const char *refname, int depth, cleft_oid *oid_out, char *symref_out, size_t symref_sz) {
    if (depth > 16) {
        return CLEFT_ERR_FORMAT;
    }
    char path[CLEFT_PATH_MAX];
    bool root_pseudo = is_root_pseudoref(refname);
    bool per_wt = root_pseudo ||
                  strncmp(refname, "refs/bisect/", 12) == 0 ||
                  strncmp(refname, "refs/worktree/", 14) == 0 ||
                  strncmp(refname, "refs/rewritten/", 15) == 0;
    const char *base = per_wt ? git_dir : common_dir;
    if (cleft_path_join(path, sizeof(path), base, refname) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    int rc = cleft_read_entire_file(path, &raw, &len);
    if (rc == CLEFT_OK) {
        char buf[CLEFT_PATH_MAX];
        size_t cp = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
        memcpy(buf, raw, cp);
        buf[cp] = '\0';
        free(raw);
        trim_right_ws(buf);
        if (strncmp(buf, "ref:", 4) == 0) {
            const char *target = buf + 4;
            while (*target == ' ' || *target == '\t') {
                target++;
            }
            if (depth == 0 && symref_out != NULL && symref_sz > 0) {
                snprintf(symref_out, symref_sz, "%s", target);
            }
            return resolve_ref_depth(git_dir, common_dir, alg, target, depth + 1, oid_out, NULL, 0);
        }
        return cleft_oid_from_hex(buf, strlen(buf), alg, oid_out);
    }
    if (per_wt) {
        return CLEFT_ERR_NOTFOUND;
    }
    return read_packed_ref(common_dir, alg, refname, oid_out);
}

int cleft_refs_read_head(const char *git_dir, const char *common_dir, cleft_hash_alg alg, cleft_oid *oid_out, char *symref_out, size_t symref_sz) {
    if (symref_out != NULL && symref_sz > 0) {
        symref_out[0] = '\0';
    }
    return resolve_ref_depth(git_dir, common_dir, alg, "HEAD", 0, oid_out, symref_out, symref_sz);
}

int cleft_refs_resolve_ref(const char *git_dir, const char *common_dir, cleft_hash_alg alg, const char *refname, cleft_oid *oid_out) {
    return resolve_ref_depth(git_dir, common_dir, alg, refname, 0, oid_out, NULL, 0);
}

static int parse_commit_fields(const uint8_t *data, size_t len, cleft_hash_alg alg, cleft_oid *tree_oid_out, cleft_oid *first_parent_out, bool *has_parent_out) {
    size_t hexsz = cleft_oid_hexsz(alg);
    bool got_tree = false;
    bool got_parent = false;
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
        if (l == 0) {
            break;
        }
        if (!got_tree && l == 5 + hexsz && memcmp(data + start, "tree ", 5) == 0) {
            if (cleft_oid_from_hex((const char *)(data + start + 5), hexsz, alg, tree_oid_out) != CLEFT_OK) {
                return CLEFT_ERR_FORMAT;
            }
            got_tree = true;
        } else if (!got_parent && l == 7 + hexsz && memcmp(data + start, "parent ", 7) == 0) {
            if (first_parent_out != NULL) {
                if (cleft_oid_from_hex((const char *)(data + start + 7), hexsz, alg, first_parent_out) != CLEFT_OK) {
                    return CLEFT_ERR_FORMAT;
                }
            }
            got_parent = true;
        }
    }
    if (has_parent_out != NULL) {
        *has_parent_out = got_parent;
    }
    return got_tree ? CLEFT_OK : CLEFT_ERR_FORMAT;
}

static int peel_to_commit(cleft_odb *odb, const cleft_oid *start_oid, cleft_oid *commit_oid_out, cleft_oid *tree_oid_out, cleft_oid *first_parent_out, bool *has_parent_out) {
    cleft_oid cur = *start_oid;
    size_t hexsz = cleft_oid_hexsz(odb->hash_alg);
    for (int depth = 0; depth < 16; depth++) {
        cleft_obj_type otype = CLEFT_OBJ_NONE;
        uint8_t *data = NULL;
        size_t len = 0;
        int rc = cleft_odb_read(odb, &cur, &otype, &data, &len);
        if (rc != CLEFT_OK) {
            return rc;
        }
        if (otype == CLEFT_OBJ_COMMIT) {
            rc = parse_commit_fields(data, len, odb->hash_alg, tree_oid_out, first_parent_out, has_parent_out);
            free(data);
            if (rc == CLEFT_OK && commit_oid_out != NULL) {
                *commit_oid_out = cur;
            }
            return rc;
        }
        if (otype == CLEFT_OBJ_TAG) {
            bool found = false;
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
                if (l == 0) {
                    break;
                }
                if (l == 7 + hexsz && memcmp(data + start, "object ", 7) == 0) {
                    if (cleft_oid_from_hex((const char *)(data + start + 7), hexsz, odb->hash_alg, &cur) == CLEFT_OK) {
                        found = true;
                    }
                    break;
                }
            }
            free(data);
            if (!found) {
                return CLEFT_ERR_FORMAT;
            }
            continue;
        }
        free(data);
        return CLEFT_ERR_FORMAT;
    }
    return CLEFT_ERR_FORMAT;
}

int cleft_refs_commit_tree(cleft_odb *odb, const cleft_oid *commit_oid, cleft_oid *tree_oid_out, cleft_oid *first_parent_out, bool *has_parent_out) {
    return peel_to_commit(odb, commit_oid, NULL, tree_oid_out, first_parent_out, has_parent_out);
}

static CLEFT_REF_COLD int resolve_simple_name(const char *git_dir, const char *common_dir, cleft_hash_alg alg, const char *name, cleft_oid *oid_out, char *branch_out, size_t branch_sz) {
    if (branch_out != NULL && branch_sz > 0) {
        branch_out[0] = '\0';
    }
    if (strcmp(name, "HEAD") == 0 || strcmp(name, "@") == 0) {
        return cleft_refs_read_head(git_dir, common_dir, alg, oid_out, NULL, 0);
    }
    if (strlen(name) == cleft_oid_hexsz(alg) && cleft_oid_from_hex(name, strlen(name), alg, oid_out) == CLEFT_OK) {
        return CLEFT_OK;
    }
    if (strncmp(name, "refs/", 5) == 0) {
        if (cleft_refs_resolve_ref(git_dir, common_dir, alg, name, oid_out) == CLEFT_OK) {
            if (branch_out != NULL && branch_sz > 0 &&
                (strncmp(name, "refs/heads/", 11) == 0 || strncmp(name, "refs/remotes/", 13) == 0)) {
                snprintf(branch_out, branch_sz, "%s", name);
            }
            return CLEFT_OK;
        }
    }
    static const char *prefixes[6] = {
        "",
        "refs/",
        "refs/tags/",
        "refs/heads/",
        "refs/remotes/",
        "refs/remotes/"
    };
    for (int i = 0; i < 6; i++) {
        char cand[CLEFT_PATH_MAX];
        int n = i == 5
            ? snprintf(cand, sizeof(cand), "%s%s/HEAD", prefixes[i], name)
            : snprintf(cand, sizeof(cand), "%s%s", prefixes[i], name);
        if (n < 0 || (size_t)n >= sizeof(cand)) {
            continue;
        }
        if (cleft_refs_resolve_ref(git_dir, common_dir, alg, cand, oid_out) == CLEFT_OK) {
            if (branch_out != NULL && branch_sz > 0 &&
                (strncmp(cand, "refs/heads/", 11) == 0 || strncmp(cand, "refs/remotes/", 13) == 0)) {
                snprintf(branch_out, branch_sz, "%s", cand);
            }
            return CLEFT_OK;
        }
    }
    return CLEFT_ERR_NOTFOUND;
}

static CLEFT_REF_COLD int resolve_via_git_rev_parse(const char *worktree_dir, cleft_hash_alg alg, const char *spec, cleft_oid *commit_oid_out) {
    char query[CLEFT_PATH_MAX];
    int n = snprintf(query, sizeof(query), "%s^{commit}", spec);
    if (n < 0 || (size_t)n >= sizeof(query)) {
        return CLEFT_ERR_FORMAT;
    }
    cleft_buf out;
    cleft_buf_init(&out);
    const char *argv[] = {"rev-parse", "--verify", "--quiet", query, NULL};
    int rc = cleft_run_git(worktree_dir, argv, &out, NULL, NULL, 0);
    if (rc != 0 || out.len == 0) {
        cleft_buf_free(&out);
        return CLEFT_ERR_NOTFOUND;
    }
    trim_right_ws(out.data);
    int prc = cleft_oid_from_hex(out.data, strlen(out.data), alg, commit_oid_out);
    cleft_buf_free(&out);
    return prc;
}

CLEFT_REF_COLD int cleft_refs_resolve_commitish(
    const char *git_dir,
    const char *common_dir,
    const char *worktree_dir,
    cleft_odb *odb,
    const char *spec,
    cleft_oid *commit_oid_out,
    cleft_oid *tree_oid_out,
    char *resolved_branch_out,
    size_t resolved_branch_sz
) {
    if (resolved_branch_out != NULL && resolved_branch_sz > 0) {
        resolved_branch_out[0] = '\0';
    }
    const char *tilde = strchr(spec, '~');
    const char *caret = strchr(spec, '^');
    cleft_oid base_oid;
    if (tilde != NULL && caret == NULL) {
        char sh_path[CLEFT_PATH_MAX];
        struct stat sh_st;
        if (cleft_path_join(sh_path, sizeof(sh_path), common_dir, "shallow") == CLEFT_OK &&
            stat(sh_path, &sh_st) == 0 && sh_st.st_size > 0) {
            goto fallback_git;
        }
        size_t base_len = (size_t)(tilde - spec);
        char base_name[CLEFT_PATH_MAX];
        if (base_len == 0 || base_len >= sizeof(base_name)) {
            goto fallback_git;
        }
        memcpy(base_name, spec, base_len);
        base_name[base_len] = '\0';
        const char *num_s = tilde + 1;
        unsigned long steps = 1;
        if (*num_s != '\0') {
            char *endp = NULL;
            for (const char *q = num_s; *q != '\0'; q++) {
                if (!isdigit((unsigned char)*q)) {
                    goto fallback_git;
                }
            }
            steps = strtoul(num_s, &endp, 10);
            if (endp == NULL || *endp != '\0' || steps > 100000) {
                goto fallback_git;
            }
        }
        if (resolve_simple_name(git_dir, common_dir, odb->hash_alg, base_name, &base_oid, NULL, 0) != CLEFT_OK) {
            goto fallback_git;
        }
        cleft_oid cur = base_oid;
        cleft_oid tree_oid;
        cleft_oid parent_oid;
        bool has_parent = false;
        if (peel_to_commit(odb, &cur, &cur, &tree_oid, &parent_oid, &has_parent) != CLEFT_OK) {
            goto fallback_git;
        }
        for (unsigned long s = 0; s < steps; s++) {
            if (!has_parent) {
                return CLEFT_ERR_NOTFOUND;
            }
            cur = parent_oid;
            if (peel_to_commit(odb, &cur, &cur, &tree_oid, &parent_oid, &has_parent) != CLEFT_OK) {
                goto fallback_git;
            }
        }
        *commit_oid_out = cur;
        *tree_oid_out = tree_oid;
        return CLEFT_OK;
    }

    if (tilde == NULL && caret == NULL &&
        strchr(spec, ':') == NULL &&
        strstr(spec, "@{") == NULL &&
        strstr(spec, "..") == NULL &&
        strcmp(spec, "@") != 0) {
        if (resolve_simple_name(git_dir, common_dir, odb->hash_alg, spec, &base_oid, resolved_branch_out, resolved_branch_sz) == CLEFT_OK) {
            if (peel_to_commit(odb, &base_oid, commit_oid_out, tree_oid_out, NULL, NULL) == CLEFT_OK) {
                return CLEFT_OK;
            }
        }
    }

fallback_git:
    if (resolve_via_git_rev_parse(worktree_dir, odb->hash_alg, spec, &base_oid) != CLEFT_OK) {
        return CLEFT_ERR_NOTFOUND;
    }
    return peel_to_commit(odb, &base_oid, commit_oid_out, tree_oid_out, NULL, NULL);
}

CLEFT_REF_COLD bool cleft_refs_is_valid_branch_name(const char *branch) {
    if (branch == NULL || branch[0] == '\0' || branch[0] == '-' ||
        strcmp(branch, "@") == 0 || strcmp(branch, "HEAD") == 0) {
        return false;
    }
    size_t len = strlen(branch);
    if (branch[0] == '/' || branch[len - 1] == '/' || branch[len - 1] == '.') {
        return false;
    }
    size_t comp_start = 0;
    for (size_t i = 0; i <= len; i++) {
        unsigned char c = (unsigned char)branch[i];
        if (c == '\0' || c == '/') {
            size_t clen = i - comp_start;
            if (clen == 0 || branch[comp_start] == '.') {
                return false;
            }
            if (clen >= 5 && memcmp(branch + i - 5, ".lock", 5) == 0) {
                return false;
            }
            comp_start = i + 1;
            continue;
        }
        if (c < 0x20u || c == 0x7fu || c == ' ' || c == '~' || c == '^' ||
            c == ':' || c == '?' || c == '*' || c == '[' || c == '\\') {
            return false;
        }
        if (c == '.' && branch[i + 1] == '.') {
            return false;
        }
        if (c == '@' && branch[i + 1] == '{') {
            return false;
        }
    }
    return true;
}

CLEFT_REF_COLD bool cleft_refs_has_df_conflict(const char *common_dir, const char *full_ref) {
    size_t rlen = strlen(full_ref);
    char path[CLEFT_PATH_MAX];
    if (cleft_path_join(path, sizeof(path), common_dir, full_ref) == CLEFT_OK) {
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            return true;
        }
    }
    for (size_t i = 0; i < rlen; i++) {
        if (full_ref[i] == '/' && i > 0) {
            char pref[CLEFT_PATH_MAX];
            if (i < sizeof(pref)) {
                memcpy(pref, full_ref, i);
                pref[i] = '\0';
                if (cleft_path_join(path, sizeof(path), common_dir, pref) == CLEFT_OK) {
                    struct stat st;
                    if (lstat(path, &st) == 0 && !S_ISDIR(st.st_mode)) {
                        return true;
                    }
                }
            }
        }
    }
    char ppath[CLEFT_PATH_MAX];
    if (cleft_path_join(ppath, sizeof(ppath), common_dir, "packed-refs") != CLEFT_OK) {
        return false;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(ppath, &raw, &len) != CLEFT_OK) {
        return false;
    }
    bool conflict = false;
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
        if (l == 0 || raw[start] == '#' || raw[start] == '^') {
            continue;
        }
        const uint8_t *sp = memchr(raw + start, ' ', l);
        if (sp == NULL) {
            continue;
        }
        const char *ref = (const char *)(sp + 1);
        size_t clen = (size_t)((raw + start + l) - (sp + 1));
        if (clen > rlen && memcmp(ref, full_ref, rlen) == 0 && ref[rlen] == '/') {
            conflict = true;
            break;
        }
        if (rlen > clen && memcmp(full_ref, ref, clen) == 0 && full_ref[clen] == '/') {
            conflict = true;
            break;
        }
    }
    free(raw);
    return conflict;
}

CLEFT_REF_COLD bool cleft_refs_branch_exists(const char *common_dir, const char *branch) {
    char full_ref[CLEFT_PATH_MAX];
    if (strncmp(branch, "refs/heads/", 11) == 0) {
        snprintf(full_ref, sizeof(full_ref), "%s", branch);
    } else {
        snprintf(full_ref, sizeof(full_ref), "refs/heads/%s", branch);
    }
    char path[CLEFT_PATH_MAX];
    if (cleft_path_join(path, sizeof(path), common_dir, full_ref) == CLEFT_OK) {
        struct stat st;
        if (lstat(path, &st) == 0 && !S_ISDIR(st.st_mode)) {
            return true;
        }
    }
    cleft_oid dummy;
    if (read_packed_ref(common_dir, CLEFT_HASH_SHA1, full_ref, &dummy) == CLEFT_OK ||
        read_packed_ref(common_dir, CLEFT_HASH_SHA256, full_ref, &dummy) == CLEFT_OK) {
        return true;
    }
    return false;
}

static CLEFT_REF_COLD bool read_symref_target(const char *path, char *out, size_t out_sz) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(path, &raw, &len) != CLEFT_OK) {
        return false;
    }
    char buf[CLEFT_PATH_MAX];
    size_t cp = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
    memcpy(buf, raw, cp);
    buf[cp] = '\0';
    free(raw);
    trim_right_ws(buf);
    if (strncmp(buf, "ref:", 4) != 0) {
        return false;
    }
    const char *t = buf + 4;
    while (*t == ' ' || *t == '\t') {
        t++;
    }
    if (t[0] == '\0') {
        return false;
    }
    if (out != NULL && out_sz > 0) {
        snprintf(out, out_sz, "%s", t);
    }
    return true;
}

CLEFT_REF_COLD bool cleft_refs_is_symref(const char *common_dir, const char *full_ref) {
    char path[CLEFT_PATH_MAX];
    if (cleft_path_join(path, sizeof(path), common_dir, full_ref) != CLEFT_OK) {
        return false;
    }
    return read_symref_target(path, NULL, 0);
}

static CLEFT_REF_COLD bool ref_file_matches(const char *common_dir, const char *path, const char *full_ref, int mode) {
    if (mode == 1) {
        char cur[CLEFT_PATH_MAX];
        if (!read_symref_target(path, cur, sizeof(cur))) {
            return false;
        }
        for (int depth = 0; depth < 16; depth++) {
            char next_path[CLEFT_PATH_MAX];
            char next_ref[CLEFT_PATH_MAX];
            if (cleft_path_join(next_path, sizeof(next_path), common_dir, cur) != CLEFT_OK ||
                !read_symref_target(next_path, next_ref, sizeof(next_ref))) {
                break;
            }
            snprintf(cur, sizeof(cur), "%s", next_ref);
        }
        return strcmp(cur, full_ref) == 0;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(path, &raw, &len) != CLEFT_OK) {
        return false;
    }
    char buf[CLEFT_PATH_MAX];
    size_t cp = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
    memcpy(buf, raw, cp);
    buf[cp] = '\0';
    free(raw);
    trim_right_ws(buf);
    if (mode == 2) {
        if (buf[0] == '\0') {
            return false;
        }
        if (strncmp(buf, "refs/heads/", 11) != 0) {
            return strncmp(full_ref, "refs/heads/", 11) == 0 && strcmp(buf, full_ref + 11) == 0;
        }
    }
    return strcmp(buf, full_ref) == 0;
}

static CLEFT_REF_COLD bool update_refs_matches(const char *path, const char *full_ref) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(path, &raw, &len) != CLEFT_OK) {
        return false;
    }
    size_t rlen = strlen(full_ref);
    bool matched = false;
    for (size_t i = 0; i < len;) {
        char *line = (char *)(raw + i);
        size_t start = i;
        while (i < len && raw[i] != '\n') {
            i++;
        }
        size_t l = i - start;
        if (i < len) {
            i++;
        }
        while (l > 0 && (line[l - 1] == '\r' || line[l - 1] == ' ' || line[l - 1] == '\t')) {
            l--;
        }
        if (l > 11 && memcmp(line, "update-ref ", 11) == 0) {
            line += 11;
            l -= 11;
        }
        if (l == rlen && memcmp(line, full_ref, rlen) == 0) {
            matched = true;
            break;
        }
    }
    free(raw);
    return matched;
}

static CLEFT_REF_COLD bool gitdir_uses_ref(const char *common_dir, const char *wt_gitdir, const char *full_ref) {
    static const char *const files[4] = {
        "HEAD",
        "rebase-merge/head-name",
        "rebase-apply/head-name",
        "BISECT_START"
    };
    static const int modes[4] = {1, 0, 0, 2};
    char p[CLEFT_PATH_MAX];
    for (size_t i = 0; i < 4; i++) {
        if (cleft_path_join(p, sizeof(p), wt_gitdir, files[i]) == CLEFT_OK &&
            ref_file_matches(common_dir, p, full_ref, modes[i])) {
            return true;
        }
    }
    return cleft_path_join(p, sizeof(p), wt_gitdir, "rebase-merge/update-refs") == CLEFT_OK &&
           update_refs_matches(p, full_ref);
}

CLEFT_REF_COLD int cleft_refs_check_branch_checked_out_ex(
    const char *common_dir,
    const char *full_ref,
    bool check_main_head,
    char *holder_out,
    size_t holder_sz
) {
    if (check_main_head && gitdir_uses_ref(common_dir, common_dir, full_ref)) {
        if (holder_out != NULL && holder_sz > 0) {
            (void)cleft_path_dirname(common_dir, holder_out, holder_sz);
        }
        return CLEFT_ERR_EXISTS;
    }
    char wt_dir[CLEFT_PATH_MAX];
    if (cleft_path_join(wt_dir, sizeof(wt_dir), common_dir, "worktrees") != CLEFT_OK) {
        return CLEFT_OK;
    }
    DIR *d = opendir(wt_dir);
    if (d == NULL) {
        return CLEFT_OK;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        char sub[CLEFT_PATH_MAX];
        if (cleft_path_join(sub, sizeof(sub), wt_dir, ent->d_name) != CLEFT_OK) {
            continue;
        }
        if (gitdir_uses_ref(common_dir, sub, full_ref)) {
            if (holder_out != NULL && holder_sz > 0) {
                snprintf(holder_out, holder_sz, "%s", ent->d_name);
            }
            closedir(d);
            return CLEFT_ERR_EXISTS;
        }
    }
    closedir(d);
    return CLEFT_OK;
}

int cleft_refs_check_branch_checked_out(const char *common_dir, const char *full_ref, char *holder_out, size_t holder_sz) {
    return cleft_refs_check_branch_checked_out_ex(common_dir, full_ref, true, holder_out, holder_sz);
}

CLEFT_REF_COLD int cleft_refs_write_branch(const char *common_dir, const char *full_ref, const cleft_oid *oid, bool allow_overwrite) {
    if (cleft_refs_has_df_conflict(common_dir, full_ref)) {
        return CLEFT_ERR_EXISTS;
    }
    char ref_path[CLEFT_PATH_MAX];
    if (cleft_path_join(ref_path, sizeof(ref_path), common_dir, full_ref) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    if (!allow_overwrite && cleft_refs_branch_exists(common_dir, full_ref)) {
        return CLEFT_ERR_EXISTS;
    }
    char parent[CLEFT_PATH_MAX];
    if (cleft_path_dirname(ref_path, parent, sizeof(parent)) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    if (cleft_mkdir_p(parent, 0777) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }
    char lock_path[CLEFT_PATH_MAX];
    int n = snprintf(lock_path, sizeof(lock_path), "%s.lock", ref_path);
    if (n < 0 || (size_t)n >= sizeof(lock_path)) {
        return CLEFT_ERR_FORMAT;
    }
    int fd = open(lock_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    if (fd < 0) {
        return CLEFT_ERR_EXISTS;
    }
    char hex[CLEFT_OID_MAX_HEXSZ + 2];
    cleft_oid_to_hex(oid, hex);
    size_t hlen = strlen(hex);
    hex[hlen++] = '\n';
    int rc = cleft_write_all(fd, hex, hlen);
    if (close(fd) != 0 && rc == CLEFT_OK) {
        rc = CLEFT_ERR_IO;
    }
    if (rc != CLEFT_OK) {
        unlink(lock_path);
        return rc;
    }
    if (!allow_overwrite && cleft_refs_branch_exists(common_dir, full_ref)) {
        unlink(lock_path);
        return CLEFT_ERR_EXISTS;
    }
    if (rename(lock_path, ref_path) != 0) {
        unlink(lock_path);
        return CLEFT_ERR_IO;
    }
    return CLEFT_OK;
}

CLEFT_REF_COLD int cleft_refs_delete_branch(const char *common_dir, const char *full_ref) {
    char ref_path[CLEFT_PATH_MAX];
    if (cleft_path_join(ref_path, sizeof(ref_path), common_dir, full_ref) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    if (unlink(ref_path) != 0 && errno != ENOENT) {
        return CLEFT_ERR_IO;
    }
    return CLEFT_OK;
}
