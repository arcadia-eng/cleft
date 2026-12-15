#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "refs.h"
#include "util.h"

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

static CLEFT_REF_COLD bool is_per_wt_ref(const char *refname) {
    if (strncmp(refname, "refs/", 5) == 0) {
        static const char *const k_wt[3] = {"bisect/", "worktree/", "rewritten/"};
        for (int i = 0; i < 3; i++) {
            if (strncmp(refname + 5, k_wt[i], strlen(k_wt[i])) == 0) {
                return true;
            }
        }
        return false;
    }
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

static CLEFT_REF_COLD int resolve_ref_depth(
    const char *git_dir,
    const char *common_dir,
    cleft_hash_alg alg,
    const char *refname,
    cleft_oid *oid_out,
    char *symref_out,
    size_t symref_sz
) {
    char *owned = NULL;
    const char *ref = refname;
    int rc = CLEFT_ERR_FORMAT;
    for (int depth = 0; depth <= 16; depth++) {
        bool per_wt = is_per_wt_ref(ref);
        errno = 0;
        char *raw = cleft_read_joined_trimmed_alloc(per_wt ? git_dir : common_dir, ref);
        if (raw != NULL) {
            const char *target = cleft_strip_key_prefix(raw, "ref:");
            if (target != NULL) {
                if (depth == 0 && symref_out != NULL) {
                    cleft_copy_cstr(symref_out, symref_sz, target);
                }
                free(owned);
                owned = raw;
                ref = target;
                continue;
            }
            rc = cleft_oid_from_hex(raw, strlen(raw), alg, oid_out);
            free(raw);
            break;
        }
        int err = errno;
        if (err != ENOENT && err != ENOTDIR && err != EISDIR) {
            rc = err == ENOMEM ? CLEFT_ERR_NOMEM : CLEFT_ERR_IO;
        } else if (per_wt) {
            rc = CLEFT_ERR_NOTFOUND;
        } else {
            rc = cleft_scan_packed_refs(common_dir, ref, 0, (int)alg, oid_out);
            if (rc != CLEFT_OK && rc != CLEFT_ERR_FORMAT && rc != CLEFT_ERR_NOMEM) {
                rc = CLEFT_ERR_NOTFOUND;
            }
        }
        break;
    }
    free(owned);
    return rc;
}

CLEFT_REF_COLD int cleft_refs_read_head(const char *git_dir, const char *common_dir, cleft_hash_alg alg, cleft_oid *oid_out, char *symref_out, size_t symref_sz) {
    if (symref_out != NULL && symref_sz > 0) {
        symref_out[0] = '\0';
    }
    return resolve_ref_depth(git_dir, common_dir, alg, "HEAD", oid_out, symref_out, symref_sz);
}

CLEFT_REF_COLD int cleft_refs_resolve_ref(const char *git_dir, const char *common_dir, cleft_hash_alg alg, const char *refname, cleft_oid *oid_out) {
    return resolve_ref_depth(git_dir, common_dir, alg, refname, oid_out, NULL, 0);
}

static CLEFT_REF_COLD __attribute__((noinline)) int parse_oid_hdr(
    const uint8_t *line,
    size_t l,
    const char *pref,
    cleft_hash_alg alg,
    cleft_oid *out
) {
    size_t plen = strlen(pref);
    size_t hexsz = cleft_oid_hexsz(alg);
    if (l != plen + hexsz || memcmp(line, pref, plen) != 0) {
        return 0;
    }
    return (out == NULL || cleft_oid_from_hex((const char *)(line + plen), hexsz, alg, out) == CLEFT_OK) ? 1 : -1;
}

static CLEFT_REF_COLD int peel_to_commit(
    cleft_odb *odb,
    const cleft_oid *start_oid,
    cleft_oid *commit_oid_out,
    cleft_oid *tree_oid_out,
    cleft_oid *first_parent_out,
    bool *has_parent_out
) {
    cleft_oid cur = *start_oid;
    for (int depth = 0; depth < 16; depth++) {
        cleft_obj_type otype = CLEFT_OBJ_NONE;
        uint8_t *data = NULL;
        size_t len = 0;
        int rc = cleft_odb_read(odb, &cur, &otype, &data, &len);
        if (rc != CLEFT_OK) {
            return rc;
        }
        if (otype != CLEFT_OBJ_COMMIT && otype != CLEFT_OBJ_TAG) {
            free(data);
            return CLEFT_ERR_FORMAT;
        }
        bool found = false;
        bool got_parent = false;
        size_t pos = 0;
        while (pos < len) {
            const uint8_t *line = data + pos;
            const uint8_t *nl = memchr(line, '\n', len - pos);
            size_t l = nl != NULL ? (size_t)(nl - line) : (len - pos);
            pos += l + (nl != NULL ? 1u : 0u);
            if (l == 0) {
                break;
            }
            int r = !found
                ? parse_oid_hdr(line, l, otype == CLEFT_OBJ_TAG ? "object " : "tree ",
                                odb->hash_alg, otype == CLEFT_OBJ_TAG ? &cur : tree_oid_out)
                : 0;
            if (r != 0) {
                found = r > 0;
                if (r < 0 || otype == CLEFT_OBJ_TAG) {
                    break;
                }
            } else if (otype == CLEFT_OBJ_COMMIT && !got_parent) {
                r = parse_oid_hdr(line, l, "parent ", odb->hash_alg, first_parent_out);
                if (r < 0) {
                    found = false;
                    break;
                }
                got_parent = r > 0;
            }
        }
        free(data);
        if (!found) {
            return CLEFT_ERR_FORMAT;
        }
        if (otype == CLEFT_OBJ_COMMIT) {
            if (has_parent_out != NULL) {
                *has_parent_out = got_parent;
            }
            if (commit_oid_out != NULL) {
                *commit_oid_out = cur;
            }
            return CLEFT_OK;
        }
    }
    return CLEFT_ERR_FORMAT;
}

CLEFT_REF_COLD int cleft_refs_commit_tree(cleft_odb *odb, const cleft_oid *commit_oid, cleft_oid *tree_oid_out, cleft_oid *first_parent_out, bool *has_parent_out) {
    return peel_to_commit(odb, commit_oid, NULL, tree_oid_out, first_parent_out, has_parent_out);
}

static CLEFT_REF_COLD int scan_ref_cands(
    const char *git_dir,
    const char *common_dir,
    cleft_hash_alg alg,
    const char *name,
    cleft_oid *oid_out,
    char *branch_out,
    size_t branch_sz,
    bool check_ambig
) {
    static const char *const prefixes[6] = {
        "", "refs/", "refs/tags/", "refs/heads/", "refs/remotes/", "refs/remotes/"
    };
    if (!check_ambig) {
        if (strcmp(name, "HEAD") == 0 || (name[0] == '@' && name[1] == '\0')) {
            return cleft_refs_read_head(git_dir, common_dir, alg, oid_out, NULL, 0);
        }
        if (cleft_oid_from_hex(name, strlen(name), alg, oid_out) == CLEFT_OK) {
            return CLEFT_OK;
        }
    }
    char *mem = malloc(CLEFT_PATH_MAX * 2u);
    if (mem == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    char *cand = mem;
    char *sym = mem + CLEFT_PATH_MAX;
    int found = 0;
    int rc = CLEFT_ERR_NOTFOUND;
    for (int i = 0; i < 6; i++) {
        int n = snprintf(cand, CLEFT_PATH_MAX, "%s%s%s", prefixes[i], name, i == 5 ? "/HEAD" : "");
        if (n <= 0 || (size_t)n >= CLEFT_PATH_MAX) {
            rc = CLEFT_ERR_IO;
            break;
        }
        sym[0] = '\0';
        int rrc = resolve_ref_depth(git_dir, common_dir, alg, cand, oid_out, check_ambig ? NULL : sym, CLEFT_PATH_MAX);
        if (rrc == CLEFT_OK) {
            if (check_ambig) {
                if (++found > 1) {
                    rc = CLEFT_OK;
                    break;
                }
                continue;
            }
            if (branch_out != NULL && strncmp(cand, "refs/", 5) == 0 && strncmp(cand, "refs/tags/", 10) != 0) {
                const char *out_ref = (strncmp(cand, "refs/remotes/", 13) == 0 &&
                                       strncmp(sym, "refs/remotes/", 13) == 0) ? sym : cand;
                cleft_copy_cstr(branch_out, branch_sz, out_ref);
            }
            rc = CLEFT_OK;
            break;
        }
        if (rrc == CLEFT_ERR_NOMEM || rrc == CLEFT_ERR_IO) {
            rc = rrc;
            break;
        }
    }
    free(mem);
    return rc;
}

CLEFT_REF_COLD int cleft_refs_is_ambiguous_name(const char *git_dir, const char *common_dir, cleft_hash_alg alg, const char *name) {
    int rc = scan_ref_cands(git_dir, common_dir, alg, name, NULL, NULL, 0, true);
    if (rc == CLEFT_ERR_NOTFOUND) {
        return 0;
    }
    return rc == CLEFT_ERR_IO ? -1 : 1;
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
    cleft_oid base_oid;
    if (strchr(spec, '^') == NULL) {
        unsigned long steps = 0;
        char *owned_base = NULL;
        const char *cand_name = NULL;
        if (tilde != NULL) {
            struct stat sh_st;
            size_t base_len = (size_t)(tilde - spec);
            if (!(cleft_joined_stat(common_dir, "shallow", &sh_st, true) && sh_st.st_size > 0) &&
                base_len > 0 && base_len < CLEFT_PATH_MAX) {
                const char *q = tilde + 1;
                steps = *q == '\0' ? 1 : 0;
                while (*q >= '0' && *q <= '9' && (steps = steps * 10u + (unsigned long)(*q - '0')) <= 100000) {
                    q++;
                }
                if (*q == '\0') {
                    owned_base = cleft_strdup_n(spec, base_len);
                    cand_name = owned_base;
                }
            }
        } else if (strchr(spec, ':') == NULL && strstr(spec, "@{") == NULL &&
                   strstr(spec, "..") == NULL && !(spec[0] == '@' && spec[1] == '\0')) {
            cand_name = spec;
        }
        int s_rc = cand_name != NULL
            ? scan_ref_cands(git_dir, common_dir, odb->hash_alg, cand_name, &base_oid,
                             tilde == NULL ? resolved_branch_out : NULL, resolved_branch_sz, false)
            : CLEFT_ERR_NOTFOUND;
        free(owned_base);
        if (s_rc == CLEFT_OK) {
            cleft_oid parent_oid;
            bool has_parent = false;
            for (unsigned long s = 0;; s++) {
                if (peel_to_commit(odb, &base_oid, &base_oid, tree_oid_out, &parent_oid, &has_parent) != CLEFT_OK) {
                    break;
                }
                if (s == steps) {
                    *commit_oid_out = base_oid;
                    return CLEFT_OK;
                }
                if (!has_parent) {
                    return CLEFT_ERR_NOTFOUND;
                }
                base_oid = parent_oid;
            }
        }
    }

    cleft_buf qbuf;
    cleft_buf_init(&qbuf);
    const char *q = spec;
    int prc = CLEFT_ERR_NOTFOUND;
    if (spec[0] == ':' ||
        (cleft_buf_appendf(&qbuf, "%s^{commit}", spec) == CLEFT_OK && (q = qbuf.data) != NULL)) {
        static const char *const k_argv[5] = {"rev-parse", "--verify", "--quiet", NULL, NULL};
        const char *argv[5];
        memcpy(argv, k_argv, sizeof(k_argv));
        argv[3] = q;
        cleft_buf out;
        cleft_buf_init(&out);
        if (cleft_run_git_trimmed(worktree_dir, argv, false, &out)) {
            prc = cleft_oid_from_hex(out.data, strlen(out.data), odb->hash_alg, &base_oid);
        }
        cleft_buf_free(&out);
    }
    cleft_buf_free(&qbuf);
    if (prc != CLEFT_OK) {
        return CLEFT_ERR_NOTFOUND;
    }
    return peel_to_commit(odb, &base_oid, commit_oid_out, tree_oid_out, NULL, NULL);
}

CLEFT_REF_COLD bool cleft_refs_is_valid_branch_name(const char *branch) {
    if (branch == NULL || branch[0] == '\0' || branch[0] == '-' ||
        (branch[0] == '@' && branch[1] == '\0') || strcmp(branch, "HEAD") == 0) {
        return false;
    }
    size_t len = strlen(branch);
    if (branch[len - 1] == '.') {
        return false;
    }
    size_t comp_start = 0;
    for (size_t i = 0; i <= len; i++) {
        unsigned char c = (unsigned char)branch[i];
        if (c == '\0' || c == '/') {
            size_t clen = i - comp_start;
            if (clen == 0 || branch[comp_start] == '.' ||
                (clen >= 5 && memcmp(branch + i - 5, ".lock", 5) == 0)) {
                return false;
            }
            comp_start = i + 1;
            continue;
        }
        if (c <= 0x20u || c == 0x7fu || strchr("~^:?*[\\", (int)c) != NULL ||
            (c == '.' && branch[i + 1] == '.') ||
            (c == '@' && branch[i + 1] == '{')) {
            return false;
        }
    }
    return true;
}

CLEFT_REF_COLD bool cleft_refs_has_df_conflict(const char *common_dir, const char *full_ref) {
    char *path = cleft_path_join_alloc(common_dir, full_ref);
    bool conflict = false;
    if (path != NULL) {
        struct stat st;
        conflict = lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
        size_t base_len = cleft_path_trim_len(common_dir);
        size_t start = (base_len == 1 && common_dir[0] == '/') ? 1 : base_len + 1;
        for (char *p = path + start; !conflict && *p != '\0'; p++) {
            if (*p == '/') {
                *p = '\0';
                conflict = lstat(path, &st) == 0 && !S_ISDIR(st.st_mode);
                *p = '/';
            }
        }
        free(path);
    }
    return conflict || cleft_scan_packed_refs(common_dir, full_ref, 1, 0, NULL) == CLEFT_OK;
}

CLEFT_REF_COLD bool cleft_refs_branch_exists(const char *common_dir, const char *branch) {
    cleft_buf b;
    cleft_buf_init(&b);
    const char *ref = branch;
    if (strncmp(branch, "refs/heads/", 11) != 0 && cleft_buf_appendf(&b, "refs/heads/%s", branch) == CLEFT_OK) {
        ref = b.data;
    }
    struct stat st;
    bool ok = (cleft_joined_stat(common_dir, ref, &st, false) && !S_ISDIR(st.st_mode)) ||
              cleft_scan_packed_refs(common_dir, ref, 0, 0, NULL) == CLEFT_OK;
    cleft_buf_free(&b);
    return ok;
}

CLEFT_REF_COLD bool cleft_refs_is_symref(const char *common_dir, const char *full_ref) {
    return cleft_read_symref_joined(common_dir, full_ref, NULL, 0);
}

static CLEFT_REF_COLD bool same_ref(const char *dir, const char *held, const char *requested) {
    if (strcmp(held, requested) == 0) {
        return true;
    }
    struct stat a, b;
    if (cleft_str_eq_ci(held, requested)) {
        return cleft_joined_stat(dir, "head", &a, false) &&
               cleft_joined_stat(dir, "HEAD", &b, false) &&
               a.st_dev == b.st_dev && a.st_ino == b.st_ino;
    }
    for (const unsigned char *p = (const unsigned char *)requested; *p; p++) {
        if (*p >= 128) {
            return cleft_joined_stat(dir, requested, &a, false) &&
                   cleft_joined_stat(dir, held, &b, false) &&
                   a.st_dev == b.st_dev && a.st_ino == b.st_ino;
        }
    }
    return false;
}

static CLEFT_REF_COLD int admin_read_status(void) {
    return errno == 0 || errno == ENOENT || errno == ENOTDIR ? CLEFT_OK : CLEFT_ERR_IO;
}

static CLEFT_REF_COLD bool ref_file_matches(const char *common_dir, const char *wt_gitdir, const char *name, const char *full_ref, bool bisect) {
    char *buf = cleft_read_joined_trimmed_alloc(wt_gitdir, name);
    if (buf == NULL) {
        return errno == ENOMEM;
    }
    bool ok = false;
    if (!bisect || buf[0] != '\0') {
        if (bisect && strncmp(buf, "refs/heads/", 11) != 0) {
            cleft_buf branch = {0};
            ok = cleft_buf_appendf(&branch, "refs/heads/%s", buf) != CLEFT_OK ||
                 same_ref(common_dir, branch.data, full_ref);
            cleft_buf_free(&branch);
        } else {
            ok = same_ref(common_dir, buf, full_ref);
        }
    }
    free(buf);
    return ok;
}

static CLEFT_REF_COLD int check_gitdir_ref(const char *common_dir, const char *wt_gitdir, const char *full_ref, char *cur) {
    if (cleft_read_symref_joined(wt_gitdir, "HEAD", cur, CLEFT_PATH_MAX)) {
        for (int depth = 0; depth < 16; depth++) {
            if (!cleft_read_symref_joined(common_dir, cur, cur, CLEFT_PATH_MAX)) {
                if (admin_read_status() != CLEFT_OK) {
                    return CLEFT_ERR_IO;
                }
                break;
            }
        }
        if (same_ref(common_dir, cur, full_ref)) {
            return CLEFT_ERR_EXISTS;
        }
    } else if (admin_read_status() != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }
    if (ref_file_matches(common_dir, wt_gitdir, "rebase-merge/head-name", full_ref, false) ||
        ref_file_matches(common_dir, wt_gitdir, "rebase-apply/head-name", full_ref, false) ||
        ref_file_matches(common_dir, wt_gitdir, "BISECT_START", full_ref, true)) {
        return CLEFT_ERR_EXISTS;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    int urc = cleft_read_joined_file(wt_gitdir, "rebase-merge/update-refs", &raw, &len);
    if (urc != CLEFT_OK) {
        return urc == CLEFT_ERR_NOMEM ? urc : CLEFT_OK;
    }
    bool matched = false;
    size_t pos = 0;
    const uint8_t *lp = NULL;
    size_t l = 0;
    while (cleft_next_line(raw, len, &pos, &lp, &l)) {
        const char *line = (const char *)lp;
        while (l > 0 && (line[l - 1] == ' ' || line[l - 1] == '\t')) {
            l--;
        }
        if (l > 11 && memcmp(line, "update-ref ", 11) == 0) {
            line += 11;
            l -= 11;
        }
        raw[(size_t)(line - (const char *)raw) + l] = '\0';
        if (strncmp(line, "refs/", 5) == 0 && same_ref(common_dir, line, full_ref)) {
            matched = true;
            break;
        }
    }
    free(raw);
    return matched ? CLEFT_ERR_EXISTS : CLEFT_OK;
}

static CLEFT_REF_COLD int check_destination(const char *admin, const char *dest, char *root) {
    errno = 0;
    if (!cleft_resolve_admin_wt_root(admin, 0u, root, CLEFT_PATH_MAX)) {
        return admin_read_status();
    }
    if (strcmp(root, dest) == 0) {
        return CLEFT_ERR_EXISTS;
    }
    struct stat st;
    if (stat(root, &st) == 0) {
        return CLEFT_OK;
    }
    cleft_canonicalize_path_best(root, root, CLEFT_PATH_MAX);
    if (strcmp(root, dest) == 0) {
        return CLEFT_ERR_EXISTS;
    }
#ifdef __APPLE__
    if (cleft_str_eq_ci(root, dest) && cleft_path_step_parent(root, CLEFT_PATH_MAX)) {
        return pathconf(root, _PC_CASE_SENSITIVE) == 0 ? CLEFT_ERR_EXISTS : CLEFT_OK;
    }
#endif
    return CLEFT_OK;
}

CLEFT_REF_COLD int cleft_refs_check_worktrees(
    const char *common_dir,
    const char *full_ref,
    bool check_main_head,
    const char *dest,
    bool *locked,
    char *holder
) {
    if (holder != NULL) {
        holder[0] = '\0';
    }
    char (*b)[CLEFT_PATH_MAX] = malloc(3 * sizeof(*b));
    if (b == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    if (full_ref != NULL && check_main_head) {
        int rc = check_gitdir_ref(common_dir, common_dir, full_ref, b[2]);
        if (rc != CLEFT_OK) {
            if (rc == CLEFT_ERR_EXISTS && holder != NULL) {
                (void)cleft_path_dirname(common_dir, holder, CLEFT_PATH_MAX);
            }
            free(b);
            return rc;
        }
    }
    errno = 0;
    DIR *d = cleft_opendir_joined(common_dir, "worktrees", b[0], CLEFT_PATH_MAX);
    int rc = CLEFT_OK;
    if (d == NULL) {
        rc = errno == ENOENT ? CLEFT_OK : CLEFT_ERR_IO;
    } else {
        const char *name;
        while ((name = cleft_readdir_joined(d, b[0], b[1], CLEFT_PATH_MAX)) != NULL) {
            if (dest != NULL) {
                rc = check_destination(b[1], dest, b[2]);
                if (rc == CLEFT_ERR_EXISTS && locked != NULL) {
                    *locked = cleft_joined_stat(b[1], "locked", NULL, false);
                }
                if (rc != CLEFT_OK) {
                    break;
                }
            }
            if (full_ref != NULL) {
                rc = check_gitdir_ref(common_dir, b[1], full_ref, b[2]);
                if (rc == CLEFT_ERR_EXISTS && holder != NULL) {
                    cleft_copy_cstr(holder, CLEFT_PATH_MAX, name);
                }
                if (rc != CLEFT_OK) {
                    break;
                }
            }
        }
        closedir(d);
    }
    free(b);
    return rc;
}

CLEFT_REF_COLD int cleft_refs_write_branch(const char *common_dir, const char *full_ref, const cleft_oid *oid, bool allow_overwrite) {
    if (cleft_refs_has_df_conflict(common_dir, full_ref) ||
        (!allow_overwrite && cleft_refs_branch_exists(common_dir, full_ref))) {
        return CLEFT_ERR_EXISTS;
    }
    char *ref_path = cleft_path_join_alloc(common_dir, full_ref);
    if (ref_path == NULL) {
        return CLEFT_ERR_FORMAT;
    }
    cleft_buf lock;
    cleft_buf_init(&lock);
    int rc = CLEFT_OK;
    char *slash = strrchr(ref_path, '/');
    if (slash != NULL && slash > ref_path) {
        *slash = '\0';
        rc = cleft_mkdir_p(ref_path, 0777);
        *slash = '/';
    }
    if (rc != CLEFT_OK) {
        goto done;
    }
    if (cleft_buf_appendf(&lock, "%s.lock", ref_path) != CLEFT_OK) {
        rc = CLEFT_ERR_FORMAT;
        goto done;
    }
    int fd = open(lock.data, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    if (fd < 0) {
        rc = CLEFT_ERR_EXISTS;
        goto done;
    }
    char hex[CLEFT_OID_MAX_HEXSZ + 2];
    cleft_oid_to_hex(oid, hex);
    size_t hlen = (size_t)oid->len * 2;
    hex[hlen++] = '\n';
    rc = cleft_write_all(fd, hex, hlen);
    if (close(fd) != 0 && rc == CLEFT_OK) {
        rc = CLEFT_ERR_IO;
    }
    if (rc == CLEFT_OK && !allow_overwrite && cleft_refs_branch_exists(common_dir, full_ref)) {
        rc = CLEFT_ERR_EXISTS;
    }
    if (rc == CLEFT_OK && rename(lock.data, ref_path) != 0) {
        rc = CLEFT_ERR_IO;
    }
    if (rc != CLEFT_OK) {
        unlink(lock.data);
    }
done:
    cleft_buf_free(&lock);
    free(ref_path);
    return rc;
}

CLEFT_REF_COLD int cleft_refs_delete_branch(const char *common_dir, const char *full_ref) {
    return cleft_joined_unlink(common_dir, full_ref);
}
