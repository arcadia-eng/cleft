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

static void trim_right_ws(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
}

static int read_packed_ref(const char *common_dir, cleft_hash_alg alg, const char *refname, cleft_oid *oid_out) {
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

static int resolve_ref_depth(const char *git_dir, const char *common_dir, cleft_hash_alg alg, const char *refname, int depth, cleft_oid *oid_out, char *symref_out, size_t symref_sz) {
    if (depth > 16) {
        return CLEFT_ERR_FORMAT;
    }
    char path[CLEFT_PATH_MAX];
    bool per_wt = strcmp(refname, "HEAD") == 0 ||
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

static int peel_to_commit(cleft_odb *odb, const cleft_oid *in_oid, cleft_oid *commit_oid_out, cleft_oid *tree_oid_out, cleft_oid *first_parent_out, bool *has_parent_out) {
    cleft_oid cur = *in_oid;
    for (int hop = 0; hop < 8; hop++) {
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
            if (rc != CLEFT_OK) {
                return rc;
            }
            if (commit_oid_out != NULL) {
                *commit_oid_out = cur;
            }
            return CLEFT_OK;
        }
        if (otype == CLEFT_OBJ_TAG) {
            size_t hexsz = cleft_oid_hexsz(odb->hash_alg);
            if (len < 7 + hexsz || memcmp(data, "object ", 7) != 0) {
                free(data);
                return CLEFT_ERR_FORMAT;
            }
            rc = cleft_oid_from_hex((const char *)(data + 7), hexsz, odb->hash_alg, &cur);
            free(data);
            if (rc != CLEFT_OK) {
                return rc;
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

static int resolve_simple_name(const char *git_dir, const char *common_dir, cleft_hash_alg alg, const char *name, cleft_oid *oid_out, char *branch_out, size_t branch_sz) {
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
            if (strncmp(name, "refs/heads/", 11) == 0 && branch_out != NULL && branch_sz > 0) {
                snprintf(branch_out, branch_sz, "%s", name);
            }
            return CLEFT_OK;
        }
    }
    static const char *prefixes[5] = {
        "refs/heads/",
        "refs/tags/",
        "refs/remotes/",
        "refs/",
        ""
    };
    for (int i = 0; i < 5; i++) {
        char cand[CLEFT_PATH_MAX];
        int n = snprintf(cand, sizeof(cand), "%s%s", prefixes[i], name);
        if (n < 0 || (size_t)n >= sizeof(cand)) {
            continue;
        }
        if (cleft_refs_resolve_ref(git_dir, common_dir, alg, cand, oid_out) == CLEFT_OK) {
            if (i == 0 && branch_out != NULL && branch_sz > 0) {
                snprintf(branch_out, branch_sz, "%s", cand);
            }
            return CLEFT_OK;
        }
    }
    return CLEFT_ERR_NOTFOUND;
}

static int resolve_via_git_rev_parse(const char *worktree_dir, cleft_hash_alg alg, const char *spec, cleft_oid *commit_oid_out) {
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

int cleft_refs_resolve_commitish(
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

    if (tilde == NULL && caret == NULL && strchr(spec, ':') == NULL && strchr(spec, '@') == NULL) {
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

bool cleft_refs_branch_exists(const char *common_dir, const char *branch) {
    char full_ref[CLEFT_PATH_MAX];
    if (strncmp(branch, "refs/heads/", 11) == 0) {
        snprintf(full_ref, sizeof(full_ref), "%s", branch);
    } else {
        snprintf(full_ref, sizeof(full_ref), "refs/heads/%s", branch);
    }
    char path[CLEFT_PATH_MAX];
    if (cleft_path_join(path, sizeof(path), common_dir, full_ref) == CLEFT_OK) {
        struct stat st;
        if (stat(path, &st) == 0) {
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

static bool head_points_to_ref(const char *head_path, const char *full_ref) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(head_path, &raw, &len) != CLEFT_OK) {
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
    const char *p = buf + 4;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return strcmp(p, full_ref) == 0;
}

int cleft_refs_check_branch_checked_out(const char *common_dir, const char *full_ref, char *holder_out, size_t holder_sz) {
    char main_head[CLEFT_PATH_MAX];
    if (cleft_path_join(main_head, sizeof(main_head), common_dir, "HEAD") == CLEFT_OK) {
        if (head_points_to_ref(main_head, full_ref)) {
            if (holder_out != NULL && holder_sz > 0) {
                (void)cleft_path_dirname(common_dir, holder_out, holder_sz);
            }
            return CLEFT_ERR_EXISTS;
        }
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
        if (ent->d_name[0] == '.') {
            continue;
        }
        char sub[CLEFT_PATH_MAX];
        char head_p[CLEFT_PATH_MAX];
        if (cleft_path_join(sub, sizeof(sub), wt_dir, ent->d_name) != CLEFT_OK ||
            cleft_path_join(head_p, sizeof(head_p), sub, "HEAD") != CLEFT_OK) {
            continue;
        }
        if (head_points_to_ref(head_p, full_ref)) {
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

int cleft_refs_write_branch(const char *common_dir, const char *full_ref, const cleft_oid *oid, bool allow_overwrite) {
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

int cleft_refs_delete_branch(const char *common_dir, const char *full_ref) {
    char ref_path[CLEFT_PATH_MAX];
    if (cleft_path_join(ref_path, sizeof(ref_path), common_dir, full_ref) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    if (unlink(ref_path) != 0 && errno != ENOENT) {
        return CLEFT_ERR_IO;
    }
    return CLEFT_OK;
}
