#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "worktree.h"
#include "config.h"
#include "cow.h"
#include "index.h"
#include "odb.h"
#include "refs.h"
#include "tree.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__clang__)
#define CLEFT_WT_COLD __attribute__((cold, minsize))
#else
#define CLEFT_WT_COLD __attribute__((cold))
#endif

static volatile sig_atomic_t g_cleft_cancel = 0;

static const char *const k_git_env_vars[4] = {
    "GIT_DIR",
    "GIT_WORK_TREE",
    "GIT_INDEX_FILE",
    "GIT_COMMON_DIR"
};

static void cleft_sig_handler(int sig) {
    g_cleft_cancel = sig;
}

static void trim_ws_end(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
}

static bool is_git_dir(const char *dir) {
    char head[CLEFT_PATH_MAX];
    struct stat st;
    if (cleft_path_join(head, sizeof(head), dir, "HEAD") != CLEFT_OK) {
        return false;
    }
    return stat(head, &st) == 0 && S_ISREG(st.st_mode);
}

static int resolve_common_dir(const char *git_dir, char *common_out, size_t common_sz) {
    char cd_file[CLEFT_PATH_MAX];
    if (cleft_path_join(cd_file, sizeof(cd_file), git_dir, "commondir") != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(cd_file, &raw, &len) != CLEFT_OK) {
        return cleft_path_realpath(git_dir, common_out, common_sz);
    }
    char rel[CLEFT_PATH_MAX];
    size_t cp = len < sizeof(rel) - 1 ? len : sizeof(rel) - 1;
    memcpy(rel, raw, cp);
    rel[cp] = '\0';
    free(raw);
    trim_ws_end(rel);
    if (rel[0] == '/') {
        return cleft_path_realpath(rel, common_out, common_sz);
    }
    char joined[CLEFT_PATH_MAX];
    if (cleft_path_join(joined, sizeof(joined), git_dir, rel) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    return cleft_path_realpath(joined, common_out, common_sz);
}

static CLEFT_WT_COLD size_t ceiling_prefix_len(const char *cur) {
    const char *env = getenv("GIT_CEILING_DIRECTORIES");
    if (env == NULL || env[0] == '\0') {
        return 0;
    }
    size_t cur_len = strlen(cur);
    size_t best = 0;
    bool resolve_symlinks = true;
    const char *p = env;
    for (;;) {
        const char *sep = strchr(p, ':');
        size_t elen = sep != NULL ? (size_t)(sep - p) : strlen(p);
        if (elen == 0) {
            resolve_symlinks = false;
        } else if (p[0] == '/' && elen < CLEFT_PATH_MAX) {
            char ent[CLEFT_PATH_MAX];
            memcpy(ent, p, elen);
            ent[elen] = '\0';
            while (elen > 1 && ent[elen - 1] == '/') {
                ent[--elen] = '\0';
            }
            char norm[CLEFT_PATH_MAX];
            const char *cmp = ent;
            if (resolve_symlinks && cleft_path_realpath(ent, norm, sizeof(norm)) == CLEFT_OK) {
                cmp = norm;
            }
            size_t nlen = strlen(cmp);
            while (nlen > 1 && cmp[nlen - 1] == '/') {
                nlen--;
            }
            if (nlen == 1 && cmp[0] == '/') {
                if (cur_len > 1 && best < 1) {
                    best = 1;
                }
            } else if (cur_len > nlen && memcmp(cur, cmp, nlen) == 0 && cur[nlen] == '/') {
                if (nlen > best) {
                    best = nlen;
                }
            }
        }
        if (sep == NULL) {
            break;
        }
        p = sep + 1;
    }
    return best;
}

CLEFT_WT_COLD int cleft_repo_discover(const char *start_dir, cleft_repo *repo) {
    memset(repo, 0, sizeof(*repo));
    char cur[CLEFT_PATH_MAX];
    if (start_dir != NULL && start_dir[0] != '\0') {
        if (cleft_path_realpath(start_dir, cur, sizeof(cur)) != CLEFT_OK) {
            return CLEFT_ERR_NOTFOUND;
        }
    } else {
        if (getcwd(cur, sizeof(cur)) == NULL) {
            return CLEFT_ERR_IO;
        }
    }
    size_t ceil_len = ceiling_prefix_len(cur);

    for (;;) {
        char dotgit[CLEFT_PATH_MAX];
        if (cleft_path_join(dotgit, sizeof(dotgit), cur, ".git") == CLEFT_OK) {
            struct stat st;
            if (stat(dotgit, &st) == 0) {
                if (S_ISDIR(st.st_mode) && is_git_dir(dotgit)) {
                    snprintf(repo->top_level, sizeof(repo->top_level), "%s", cur);
                    if (cleft_path_realpath(dotgit, repo->git_dir, sizeof(repo->git_dir)) != CLEFT_OK) {
                        return CLEFT_ERR_IO;
                    }
                    return resolve_common_dir(repo->git_dir, repo->common_dir, sizeof(repo->common_dir));
                }
                if (S_ISREG(st.st_mode)) {
                    uint8_t *raw = NULL;
                    size_t len = 0;
                    if (cleft_read_entire_file(dotgit, &raw, &len) == CLEFT_OK) {
                        char line[CLEFT_PATH_MAX];
                        size_t cp = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
                        memcpy(line, raw, cp);
                        line[cp] = '\0';
                        free(raw);
                        trim_ws_end(line);
                        if (strncmp(line, "gitdir:", 7) == 0) {
                            const char *gd = line + 7;
                            while (*gd == ' ' || *gd == '\t') {
                                gd++;
                            }
                            char resolved_gd[CLEFT_PATH_MAX];
                            if (gd[0] == '/') {
                                snprintf(resolved_gd, sizeof(resolved_gd), "%s", gd);
                            } else {
                                if (cleft_path_join(resolved_gd, sizeof(resolved_gd), cur, gd) != CLEFT_OK) {
                                    return CLEFT_ERR_FORMAT;
                                }
                            }
                            snprintf(repo->top_level, sizeof(repo->top_level), "%s", cur);
                            if (cleft_path_realpath(resolved_gd, repo->git_dir, sizeof(repo->git_dir)) != CLEFT_OK) {
                                return CLEFT_ERR_IO;
                            }
                            return resolve_common_dir(repo->git_dir, repo->common_dir, sizeof(repo->common_dir));
                        }
                    }
                }
            }
        }
        if (is_git_dir(cur)) {
            repo->is_bare = true;
            if (cleft_path_realpath(cur, repo->git_dir, sizeof(repo->git_dir)) != CLEFT_OK) {
                return CLEFT_ERR_IO;
            }
            return resolve_common_dir(repo->git_dir, repo->common_dir, sizeof(repo->common_dir));
        }
        if (strcmp(cur, "/") == 0) {
            break;
        }
        char parent[CLEFT_PATH_MAX];
        if (cleft_path_dirname(cur, parent, sizeof(parent)) != CLEFT_OK || strcmp(parent, cur) == 0) {
            break;
        }
        if (ceil_len > 0 && strlen(parent) <= ceil_len) {
            break;
        }
        snprintf(cur, sizeof(cur), "%s", parent);
    }
    return CLEFT_ERR_NOTFOUND;
}

static bool hook_exists_exec(const cleft_config *cfg, const char *common_dir, const char *top_level, const char *hook_name, char *path_out, size_t path_sz) {
    char hdir[CLEFT_PATH_MAX];
    if (cfg->hooks_path[0] != '\0') {
        if (cfg->hooks_path[0] == '/') {
            snprintf(hdir, sizeof(hdir), "%s", cfg->hooks_path);
        } else if (top_level != NULL && top_level[0] != '\0') {
            if (cleft_path_join(hdir, sizeof(hdir), top_level, cfg->hooks_path) != CLEFT_OK) {
                return false;
            }
        } else {
            return false;
        }
    } else {
        if (cleft_path_join(hdir, sizeof(hdir), common_dir, "hooks") != CLEFT_OK) {
            return false;
        }
    }
    char hpath[CLEFT_PATH_MAX];
    if (cleft_path_join(hpath, sizeof(hpath), hdir, hook_name) != CLEFT_OK) {
        return false;
    }
    if (access(hpath, X_OK) == 0) {
        if (path_out != NULL && path_sz > 0) {
            snprintf(path_out, path_sz, "%s", hpath);
        }
        return true;
    }
    return false;
}

static CLEFT_WT_COLD int run_post_checkout_hook(
    const char *hook_path,
    const char *dest_root,
    cleft_hash_alg alg,
    const cleft_oid *new_commit,
    bool redirect_stdout_to_stderr
) {
    cleft_oid zero;
    memset(&zero, 0, sizeof(zero));
    zero.len = (uint8_t)cleft_oid_rawsz(alg);
    char zero_hex[CLEFT_OID_MAX_HEXSZ + 1];
    char new_hex[CLEFT_OID_MAX_HEXSZ + 1];
    cleft_oid_to_hex(&zero, zero_hex);
    cleft_oid_to_hex(new_commit, new_hex);

    pid_t pid = fork();
    if (pid < 0) {
        return 127;
    }
    if (pid == 0) {
        if (chdir(dest_root) != 0) {
            _exit(127);
        }
        for (size_t i = 0; i < 4; i++) {
            unsetenv(k_git_env_vars[i]);
        }
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            if (dup2(devnull, STDIN_FILENO) < 0) {
                _exit(127);
            }
            if (devnull != STDIN_FILENO) {
                close(devnull);
            }
        }
        if (redirect_stdout_to_stderr) {
            if (dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
                _exit(127);
            }
        }
        char *argv[5];
        argv[0] = (char *)hook_path;
        argv[1] = zero_hex;
        argv[2] = new_hex;
        argv[3] = (char *)"1";
        argv[4] = NULL;
        execv(hook_path, argv);
        if (errno == ENOEXEC) {
            char *sh_argv[6];
            sh_argv[0] = (char *)"sh";
            sh_argv[1] = (char *)hook_path;
            sh_argv[2] = zero_hex;
            sh_argv[3] = new_hex;
            sh_argv[4] = (char *)"1";
            sh_argv[5] = NULL;
            execv("/bin/sh", sh_argv);
        }
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return 1;
}

typedef struct {
    char *pattern;
    bool negated;
    bool dir_only;
    bool anchored;
} inc_rule;

typedef struct {
    char *rel;
    mode_t mode;
    bool is_symlink;
} inc_candidate;

typedef struct {
    const char *src_wt;
    const char *src_wt_real;
    const char *dst_wt;
    const cleft_index *src_idx;
    const cleft_index *dst_idx;
    const inc_rule *rules;
    size_t rule_count;
    inc_candidate *cands;
    size_t cand_count;
    size_t cand_cap;
} inc_walk_ctx;

static void free_inc_rules(inc_rule *rules, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(rules[i].pattern);
    }
    free(rules);
}

static void free_inc_cands(inc_candidate *cands, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(cands[i].rel);
    }
    free(cands);
}

static CLEFT_WT_COLD int parse_include_rules(const uint8_t *raw, size_t len, inc_rule **rules_out, size_t *count_out) {
    *rules_out = NULL;
    *count_out = 0;
    inc_rule *rules = NULL;
    size_t count = 0;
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
        if (l > 0 && raw[start + l - 1] == '\r') {
            l--;
        }
        while (l > 0 && (raw[start + l - 1] == ' ' || raw[start + l - 1] == '\t')) {
            size_t bs = 0;
            size_t k = l - 1;
            while (k > 0 && raw[start + k - 1] == '\\') {
                bs++;
                k--;
            }
            if ((bs & 1u) != 0) {
                break;
            }
            l--;
        }
        if (l == 0 || l >= CLEFT_PATH_MAX) {
            continue;
        }
        char line[CLEFT_PATH_MAX];
        memcpy(line, raw + start, l);
        line[l] = '\0';
        size_t first_non_ws = 0;
        while (first_non_ws < l && (line[first_non_ws] == ' ' || line[first_non_ws] == '\t')) {
            first_non_ws++;
        }
        if (first_non_ws == l || line[0] == '#') {
            continue;
        }
        const char *p = line;
        bool negated = false;
        if (p[0] == '!') {
            negated = true;
            p++;
        } else if (p[0] == '\\' && (p[1] == '#' || p[1] == '!')) {
            p++;
        }
        size_t pl = strlen(p);
        char cleaned[CLEFT_PATH_MAX];
        size_t cl = 0;
        for (size_t k = 0; k < pl && cl + 1 < sizeof(cleaned); k++) {
            if (p[k] == '\\' && k + 1 < pl && (p[k + 1] == ' ' || p[k + 1] == '\t')) {
                cleaned[cl++] = p[++k];
            } else {
                cleaned[cl++] = p[k];
            }
        }
        cleaned[cl] = '\0';
        bool dir_only = false;
        while (cl > 0 && cleaned[cl - 1] == '/') {
            dir_only = true;
            cleaned[--cl] = '\0';
        }
        const char *pat_start = cleaned;
        bool anchored = false;
        if (pat_start[0] == '/') {
            anchored = true;
            while (pat_start[0] == '/') {
                pat_start++;
            }
        }
        if (pat_start[0] == '\0') {
            continue;
        }
        if (strchr(pat_start, '/') != NULL) {
            anchored = true;
        }
        if (count == cap) {
            size_t next_cap = cap == 0 ? 16 : cap * 2;
            inc_rule *nr = realloc(rules, next_cap * sizeof(inc_rule));
            if (nr == NULL) {
                free_inc_rules(rules, count);
                return CLEFT_ERR_NOMEM;
            }
            rules = nr;
            cap = next_cap;
        }
        size_t plen = strlen(pat_start);
        char *dup = malloc(plen + 1);
        if (dup == NULL) {
            free_inc_rules(rules, count);
            return CLEFT_ERR_NOMEM;
        }
        memcpy(dup, pat_start, plen + 1);
        rules[count].pattern = dup;
        rules[count].negated = negated;
        rules[count].dir_only = dir_only;
        rules[count].anchored = anchored;
        count++;
    }
    *rules_out = rules;
    *count_out = count;
    return CLEFT_OK;
}

static bool index_contains_path(const cleft_index *idx, const char *path) {
    if (idx == NULL || idx->count == 0) {
        return false;
    }
    size_t lo = 0;
    size_t hi = idx->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(idx->entries[mid].path, path);
        if (c == 0) {
            return true;
        }
        if (c < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return false;
}

static void eval_inc_rules(
    const inc_rule *rules,
    size_t rule_count,
    const char *rel,
    bool is_dir,
    bool parent_included,
    int parent_rule_idx,
    bool *included_out,
    int *rule_idx_out
) {
    bool included = parent_included;
    int rule_idx = parent_rule_idx;
    for (size_t r = 0; r < rule_count; r++) {
        if ((int)r < rule_idx) {
            continue;
        }
        if (cleft_gitignore_match_path(rules[r].pattern, rel, rules[r].anchored, is_dir, rules[r].dir_only)) {
            included = !rules[r].negated;
            rule_idx = (int)r;
        }
    }
    *included_out = included;
    *rule_idx_out = rule_idx;
}

static bool any_rule_can_descend(const inc_rule *rules, size_t rule_count, const char *dir_rel, int min_rule_idx) {
    for (size_t r = 0; r < rule_count; r++) {
        if (rules[r].negated || (int)r <= min_rule_idx) {
            continue;
        }
        if (cleft_gitignore_prefix_could_match(rules[r].pattern, dir_rel, rules[r].anchored)) {
            return true;
        }
    }
    return false;
}

static int add_inc_candidate(inc_walk_ctx *ctx, const char *rel, mode_t mode, bool is_symlink) {
    if (ctx->cand_count == ctx->cand_cap) {
        size_t next_cap = ctx->cand_cap == 0 ? 64 : ctx->cand_cap * 2;
        inc_candidate *nc = realloc(ctx->cands, next_cap * sizeof(inc_candidate));
        if (nc == NULL) {
            return CLEFT_ERR_NOMEM;
        }
        ctx->cands = nc;
        ctx->cand_cap = next_cap;
    }
    size_t rlen = strlen(rel);
    char *dup = malloc(rlen + 1);
    if (dup == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    memcpy(dup, rel, rlen + 1);
    ctx->cands[ctx->cand_count].rel = dup;
    ctx->cands[ctx->cand_count].mode = mode;
    ctx->cands[ctx->cand_count].is_symlink = is_symlink;
    ctx->cand_count++;
    return CLEFT_OK;
}

static CLEFT_WT_COLD int walk_include_dir(
    inc_walk_ctx *ctx,
    int dir_fd,
    const char *rel_prefix,
    bool parent_included,
    int parent_rule_idx,
    int depth
) {
    if (depth > 128) {
        return CLEFT_OK;
    }
    if (depth > 0) {
        struct stat git_st;
        if (fstatat(dir_fd, ".git", &git_st, AT_SYMLINK_NOFOLLOW) == 0) {
            return CLEFT_OK;
        }
        if (fstatat(dir_fd, "HEAD", &git_st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(git_st.st_mode)) {
            struct stat obj_st;
            struct stat ref_st;
            if (fstatat(dir_fd, "objects", &obj_st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(obj_st.st_mode) &&
                ((fstatat(dir_fd, "refs", &ref_st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(ref_st.st_mode)) ||
                 (fstatat(dir_fd, "reftable", &ref_st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(ref_st.st_mode)))) {
                return CLEFT_OK;
            }
        }
    }
    int dup_fd = fcntl(dir_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) {
        return CLEFT_ERR_IO;
    }
    DIR *d = fdopendir(dup_fd);
    if (d == NULL) {
        close(dup_fd);
        return CLEFT_ERR_IO;
    }
    struct dirent *ent;
    int rc = CLEFT_OK;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0 || strcmp(ent->d_name, ".git") == 0) {
            continue;
        }
        char rel[CLEFT_PATH_MAX];
        if (rel_prefix[0] == '\0') {
            int n = snprintf(rel, sizeof(rel), "%s", ent->d_name);
            if (n < 0 || (size_t)n >= sizeof(rel)) {
                continue;
            }
        } else {
            if (cleft_path_join(rel, sizeof(rel), rel_prefix, ent->d_name) != CLEFT_OK) {
                continue;
            }
        }
        size_t rel_len = strlen(rel);
        if (!cleft_path_is_safe(rel, rel_len)) {
            continue;
        }
        struct stat st;
        if (fstatat(dir_fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            bool child_inc = false;
            int child_ridx = -1;
            eval_inc_rules(ctx->rules, ctx->rule_count, rel, true, parent_included, parent_rule_idx, &child_inc, &child_ridx);
            if (child_inc || any_rule_can_descend(ctx->rules, ctx->rule_count, rel, child_ridx)) {
                int sub_fd = openat(dir_fd, ent->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (sub_fd >= 0) {
                    rc = walk_include_dir(ctx, sub_fd, rel, child_inc, child_ridx, depth + 1);
                    close(sub_fd);
                    if (rc != CLEFT_OK) {
                        break;
                    }
                }
            }
            continue;
        }
        if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) {
            continue;
        }
        bool file_inc = false;
        int file_ridx = -1;
        eval_inc_rules(ctx->rules, ctx->rule_count, rel, false, parent_included, parent_rule_idx, &file_inc, &file_ridx);
        if (!file_inc) {
            continue;
        }
        if (index_contains_path(ctx->src_idx, rel) || index_contains_path(ctx->dst_idx, rel)) {
            continue;
        }
        char dst_item[CLEFT_PATH_MAX];
        if (cleft_path_join(dst_item, sizeof(dst_item), ctx->dst_wt, rel) != CLEFT_OK) {
            continue;
        }
        struct stat dst_st;
        if (lstat(dst_item, &dst_st) == 0) {
            continue;
        }
        if (S_ISLNK(st.st_mode)) {
            char target[CLEFT_PATH_MAX];
            ssize_t tl = readlinkat(dir_fd, ent->d_name, target, sizeof(target) - 1);
            if (tl <= 0) {
                continue;
            }
            target[tl] = '\0';
            if (!cleft_symlink_within_root(ctx->src_wt_real, rel, target)) {
                continue;
            }
        }
        rc = add_inc_candidate(ctx, rel, st.st_mode, S_ISLNK(st.st_mode));
        if (rc != CLEFT_OK) {
            break;
        }
    }
    closedir(d);
    return rc;
}

static int cstr_ptr_cmp(const void *a, const void *b) {
    const char *const *sa = (const char *const *)a;
    const char *const *sb = (const char *const *)b;
    return strcmp(*sa, *sb);
}

static bool read_safe_include_file(const char *src_wt_real, const char *name, uint8_t **raw_out, size_t *len_out) {
    char inc_path[CLEFT_PATH_MAX];
    if (cleft_path_join(inc_path, sizeof(inc_path), src_wt_real, name) != CLEFT_OK) {
        return false;
    }
    struct stat st;
    if (lstat(inc_path, &st) != 0) {
        return false;
    }
    if (S_ISLNK(st.st_mode)) {
        char resolved[CLEFT_PATH_MAX];
        if (cleft_path_realpath(inc_path, resolved, sizeof(resolved)) != CLEFT_OK ||
            !cleft_path_is_within(src_wt_real, resolved)) {
            return false;
        }
        if (stat(resolved, &st) != 0 || !S_ISREG(st.st_mode)) {
            return false;
        }
    } else if (!S_ISREG(st.st_mode)) {
        return false;
    }
    return cleft_read_entire_file(inc_path, raw_out, len_out) == CLEFT_OK;
}

static CLEFT_WT_COLD int apply_include_file(
    const char *src_wt,
    const char *src_git_dir,
    const char *dst_wt,
    const char *dst_git_dir,
    cleft_hash_alg alg,
    uint64_t *included_out
) {
    *included_out = 0;
    if (src_wt == NULL || src_wt[0] == '\0' || dst_wt == NULL || dst_wt[0] == '\0') {
        return CLEFT_OK;
    }
    char src_wt_real[CLEFT_PATH_MAX];
    if (cleft_path_realpath(src_wt, src_wt_real, sizeof(src_wt_real)) != CLEFT_OK) {
        return CLEFT_OK;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    if (!read_safe_include_file(src_wt_real, ".cleftinclude", &raw, &len) &&
        !read_safe_include_file(src_wt_real, ".worktreeinclude", &raw, &len)) {
        return CLEFT_OK;
    }
    inc_rule *rules = NULL;
    size_t rule_count = 0;
    int prc = parse_include_rules(raw, len, &rules, &rule_count);
    free(raw);
    if (prc != CLEFT_OK || rule_count == 0) {
        free_inc_rules(rules, rule_count);
        return prc;
    }
    bool has_positive = false;
    for (size_t r = 0; r < rule_count; r++) {
        if (!rules[r].negated) {
            has_positive = true;
            break;
        }
    }
    if (!has_positive) {
        free_inc_rules(rules, rule_count);
        return CLEFT_OK;
    }

    cleft_index src_idx;
    cleft_index dst_idx;
    memset(&src_idx, 0, sizeof(src_idx));
    memset(&dst_idx, 0, sizeof(dst_idx));
    bool src_idx_loaded = false;
    bool dst_idx_loaded = false;
    if (src_git_dir != NULL && src_git_dir[0] != '\0') {
        char p[CLEFT_PATH_MAX];
        if (cleft_path_join(p, sizeof(p), src_git_dir, "index") == CLEFT_OK &&
            cleft_index_read(p, alg, &src_idx) == CLEFT_OK) {
            src_idx_loaded = true;
        }
    }
    if (dst_git_dir != NULL && dst_git_dir[0] != '\0') {
        char p[CLEFT_PATH_MAX];
        if (cleft_path_join(p, sizeof(p), dst_git_dir, "index") == CLEFT_OK &&
            cleft_index_read(p, alg, &dst_idx) == CLEFT_OK) {
            dst_idx_loaded = true;
        }
    }

    inc_walk_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.src_wt = src_wt;
    ctx.src_wt_real = src_wt_real;
    ctx.dst_wt = dst_wt;
    ctx.src_idx = src_idx_loaded ? &src_idx : NULL;
    ctx.dst_idx = dst_idx_loaded ? &dst_idx : NULL;
    ctx.rules = rules;
    ctx.rule_count = rule_count;

    int root_fd = open(src_wt_real, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd >= 0) {
        (void)walk_include_dir(&ctx, root_fd, "", false, -1, 0);
        close(root_fd);
    }

    if (ctx.cand_count > 0) {
        cleft_buf stdin_buf;
        cleft_buf ci_out;
        cleft_buf_init(&stdin_buf);
        cleft_buf_init(&ci_out);
        for (size_t i = 0; i < ctx.cand_count; i++) {
            (void)cleft_buf_append(&stdin_buf, ctx.cands[i].rel, strlen(ctx.cands[i].rel) + 1);
        }
        const char *ci_argv[] = {"check-ignore", "-z", "--stdin", NULL};
        int grc = cleft_run_git(src_wt_real, ci_argv, &ci_out, NULL, stdin_buf.data, stdin_buf.len);
        cleft_buf_free(&stdin_buf);

        if (grc == 0 && ci_out.len > 0) {
            size_t ign_count = 0;
            size_t ign_cap = 64;
            const char **ign = malloc(ign_cap * sizeof(const char *));
            if (ign != NULL) {
                size_t pos = 0;
                while (pos < ci_out.len) {
                    const char *s = ci_out.data + pos;
                    size_t sl = strlen(s);
                    pos += sl + 1;
                    if (sl == 0) {
                        continue;
                    }
                    if (ign_count == ign_cap) {
                        size_t ncap = ign_cap * 2;
                        const char **ni = realloc(ign, ncap * sizeof(const char *));
                        if (ni == NULL) {
                            break;
                        }
                        ign = ni;
                        ign_cap = ncap;
                    }
                    ign[ign_count++] = s;
                }
                qsort(ign, ign_count, sizeof(const char *), cstr_ptr_cmp);

                for (size_t i = 0; i < ctx.cand_count; i++) {
                    const char *key = ctx.cands[i].rel;
                    if (bsearch(&key, ign, ign_count, sizeof(const char *), cstr_ptr_cmp) == NULL) {
                        continue;
                    }
                    char src_item[CLEFT_PATH_MAX];
                    char dst_item[CLEFT_PATH_MAX];
                    char dst_parent[CLEFT_PATH_MAX];
                    if (cleft_path_join(src_item, sizeof(src_item), src_wt_real, key) != CLEFT_OK ||
                        cleft_path_join(dst_item, sizeof(dst_item), dst_wt, key) != CLEFT_OK ||
                        cleft_path_dirname(dst_item, dst_parent, sizeof(dst_parent)) != CLEFT_OK) {
                        continue;
                    }
                    if (cleft_mkdir_p(dst_parent, 0777) != CLEFT_OK) {
                        continue;
                    }
                    struct stat pst;
                    if (stat(dst_parent, &pst) != 0 || !S_ISDIR(pst.st_mode)) {
                        continue;
                    }
                    if (ctx.cands[i].is_symlink) {
                        char target[CLEFT_PATH_MAX];
                        ssize_t tl = readlink(src_item, target, sizeof(target) - 1);
                        if (tl > 0) {
                            target[tl] = '\0';
                            if (cleft_symlink_within_root(src_wt_real, key, target) &&
                                symlink(target, dst_item) == 0) {
                                (*included_out)++;
                            }
                        }
                    } else {
                        if (cleft_cow_clone_file_simple(src_item, dst_item, ctx.cands[i].mode & 0777u) == CLEFT_OK) {
                            (*included_out)++;
                        }
                    }
                }
                free(ign);
            }
        }
        cleft_buf_free(&ci_out);
    }

    free_inc_cands(ctx.cands, ctx.cand_count);
    if (src_idx_loaded) {
        cleft_index_free(&src_idx);
    }
    if (dst_idx_loaded) {
        cleft_index_free(&dst_idx);
    }
    free_inc_rules(rules, rule_count);
    return CLEFT_OK;
}

#define MAX_DONORS 16

static bool admin_is_initializing(const char *admin_dir) {
    char lock_file[CLEFT_PATH_MAX];
    if (cleft_path_join(lock_file, sizeof(lock_file), admin_dir, "locked") != CLEFT_OK) {
        return false;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(lock_file, &raw, &len) != CLEFT_OK) {
        return false;
    }
    bool init = len >= 12 && memcmp(raw, "initializing", 12) == 0;
    free(raw);
    return init;
}

static CLEFT_WT_COLD size_t load_donors(
    const cleft_repo *repo,
    const cleft_config *cfg,
    dev_t dest_dev,
    cleft_hash_alg alg,
    cleft_donor_wt donors[MAX_DONORS]
) {
    memset(donors, 0, sizeof(cleft_donor_wt) * MAX_DONORS);
    size_t count = 0;

    if (!repo->is_bare && repo->top_level[0] != '\0') {
        struct stat st;
        if (stat(repo->top_level, &st) == 0 && st.st_dev == dest_dev) {
            snprintf(donors[0].root_dir, sizeof(donors[0].root_dir), "%s", repo->top_level);
            if (cleft_path_join(donors[0].index_path, sizeof(donors[0].index_path), repo->git_dir, "index") == CLEFT_OK) {
                donors[0].dev = st.st_dev;
                if (cleft_index_read(donors[0].index_path, alg, &donors[0].index) == CLEFT_OK) {
                    donors[0].loaded = true;
                }
            }
            count = 1;
        }
    }

    char main_wt[CLEFT_PATH_MAX];
    if (!cfg->is_bare &&
        cleft_path_dirname(repo->common_dir, main_wt, sizeof(main_wt)) == CLEFT_OK &&
        strcmp(main_wt, repo->top_level) != 0 && count < MAX_DONORS) {
        char main_dotgit[CLEFT_PATH_MAX];
        char main_idx[CLEFT_PATH_MAX];
        struct stat st;
        struct stat dg_st;
        if (cleft_path_join(main_dotgit, sizeof(main_dotgit), main_wt, ".git") == CLEFT_OK &&
            lstat(main_dotgit, &dg_st) == 0 && S_ISDIR(dg_st.st_mode) &&
            stat(main_wt, &st) == 0 && st.st_dev == dest_dev &&
            cleft_path_join(main_idx, sizeof(main_idx), repo->common_dir, "index") == CLEFT_OK) {
            if (cleft_index_read(main_idx, alg, &donors[count].index) == CLEFT_OK) {
                snprintf(donors[count].root_dir, sizeof(donors[count].root_dir), "%s", main_wt);
                snprintf(donors[count].index_path, sizeof(donors[count].index_path), "%s", main_idx);
                donors[count].dev = st.st_dev;
                donors[count].loaded = true;
                count++;
            }
        }
    }

    char wts_dir[CLEFT_PATH_MAX];
    if (cleft_path_join(wts_dir, sizeof(wts_dir), repo->common_dir, "worktrees") != CLEFT_OK) {
        return count;
    }
    DIR *d = opendir(wts_dir);
    if (d == NULL) {
        return count;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < MAX_DONORS) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        char admin[CLEFT_PATH_MAX];
        char gd_file[CLEFT_PATH_MAX];
        char idx_file[CLEFT_PATH_MAX];
        char merge_file[CLEFT_PATH_MAX];
        if (cleft_path_join(admin, sizeof(admin), wts_dir, ent->d_name) != CLEFT_OK ||
            cleft_path_join(gd_file, sizeof(gd_file), admin, "gitdir") != CLEFT_OK ||
            cleft_path_join(idx_file, sizeof(idx_file), admin, "index") != CLEFT_OK) {
            continue;
        }
        if (admin_is_initializing(admin)) {
            continue;
        }
        struct stat mst;
        if (cleft_path_join(merge_file, sizeof(merge_file), admin, "MERGE_HEAD") == CLEFT_OK &&
            lstat(merge_file, &mst) == 0) {
            continue;
        }
        uint8_t *raw = NULL;
        size_t len = 0;
        if (cleft_read_entire_file(gd_file, &raw, &len) != CLEFT_OK) {
            continue;
        }
        char dotgit_path[CLEFT_PATH_MAX];
        size_t cp = len < sizeof(dotgit_path) - 1 ? len : sizeof(dotgit_path) - 1;
        memcpy(dotgit_path, raw, cp);
        dotgit_path[cp] = '\0';
        free(raw);
        trim_ws_end(dotgit_path);
        char wt_root[CLEFT_PATH_MAX];
        if (dotgit_path[0] != '/') {
            char abs_gd[CLEFT_PATH_MAX];
            if (cleft_path_join(abs_gd, sizeof(abs_gd), admin, dotgit_path) != CLEFT_OK ||
                cleft_path_realpath(abs_gd, dotgit_path, sizeof(dotgit_path)) != CLEFT_OK) {
                continue;
            }
        }
        struct stat dg_st;
        if (lstat(dotgit_path, &dg_st) != 0) {
            continue;
        }
        if (cleft_path_dirname(dotgit_path, wt_root, sizeof(wt_root)) != CLEFT_OK) {
            continue;
        }
        bool dup = false;
        for (size_t k = 0; k < count; k++) {
            if (strcmp(donors[k].root_dir, wt_root) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        struct stat st;
        if (stat(wt_root, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_dev != dest_dev) {
            continue;
        }
        if (cleft_index_read(idx_file, alg, &donors[count].index) == CLEFT_OK) {
            if (repo->is_bare &&
                (donors[count].index.has_unmerged ||
                 donors[count].index.has_split_or_sparse ||
                 donors[count].index.count == 0)) {
                cleft_index_free(&donors[count].index);
                continue;
            }
            snprintf(donors[count].root_dir, sizeof(donors[count].root_dir), "%s", wt_root);
            snprintf(donors[count].index_path, sizeof(donors[count].index_path), "%s", idx_file);
            donors[count].dev = st.st_dev;
            donors[count].loaded = true;
            count++;
        }
    }
    closedir(d);
    return count;
}

static void free_donors(cleft_donor_wt *donors, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (donors[i].loaded) {
            cleft_index_free(&donors[i].index);
            donors[i].loaded = false;
        }
    }
}

static const char *path_basename_ptr(const char *path) {
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        len--;
    }
    for (size_t i = len; i > 0; i--) {
        if (path[i - 1] == '/') {
            return path + i;
        }
    }
    return path;
}

static void sanitize_admin_base(const char *base_name, char *clean_base, size_t clean_sz) {
    size_t out_l = 0;
    char prev = '\0';
    for (size_t i = 0; base_name[i] != '\0' && out_l + 1 < clean_sz; i++) {
        unsigned char c = (unsigned char)base_name[i];
        if (c == '/' || (c == '.' && prev == '.')) {
            continue;
        }
        char out_c = (char)c;
        if (c <= 0x20u || c == 0x7fu || c == '~' || c == '^' || c == ':' ||
            c == '?' || c == '*' || c == '[' || c == '\\' ||
            (c == '{' && prev == '@') || (c == '.' && out_l == 0)) {
            out_c = '-';
        }
        clean_base[out_l++] = out_c;
        prev = (char)c;
    }
    while (out_l >= 5 && memcmp(clean_base + out_l - 5, ".lock", 5) == 0) {
        out_l -= 5;
    }
    if (out_l == 0 && clean_sz >= 2) {
        clean_base[out_l++] = '-';
    }
    clean_base[out_l] = '\0';
}

static int plan_unique_admin_dir(const char *common_dir, const char *base_name, char *admin_dir_out, size_t admin_sz) {
    char wts_root[CLEFT_PATH_MAX];
    if (cleft_path_join(wts_root, sizeof(wts_root), common_dir, "worktrees") != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    char clean_base[256];
    sanitize_admin_base(base_name, clean_base, sizeof(clean_base));
    for (unsigned suffix = 0; suffix < 10000; suffix++) {
        char cand[CLEFT_PATH_MAX];
        int n = suffix == 0
            ? snprintf(cand, sizeof(cand), "%s/%s", wts_root, clean_base)
            : snprintf(cand, sizeof(cand), "%s/%s%u", wts_root, clean_base, suffix);
        if (n < 0 || (size_t)n >= sizeof(cand)) {
            return CLEFT_ERR_FORMAT;
        }
        struct stat st;
        if (lstat(cand, &st) != 0) {
            if (strlen(cand) + 1 > admin_sz) {
                return CLEFT_ERR_FORMAT;
            }
            snprintf(admin_dir_out, admin_sz, "%s", cand);
            return CLEFT_OK;
        }
    }
    return CLEFT_ERR_EXISTS;
}

static int create_unique_admin_dir(const char *common_dir, const char *base_name, char *admin_dir_out, size_t admin_sz) {
    char wts_root[CLEFT_PATH_MAX];
    if (cleft_path_join(wts_root, sizeof(wts_root), common_dir, "worktrees") != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    if (cleft_mkdir_p(wts_root, 0777) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }
    char clean_base[256];
    sanitize_admin_base(base_name, clean_base, sizeof(clean_base));

    for (unsigned suffix = 0; suffix < 10000; suffix++) {
        char cand[CLEFT_PATH_MAX];
        int n = suffix == 0
            ? snprintf(cand, sizeof(cand), "%s/%s", wts_root, clean_base)
            : snprintf(cand, sizeof(cand), "%s/%s%u", wts_root, clean_base, suffix);
        if (n < 0 || (size_t)n >= sizeof(cand)) {
            return CLEFT_ERR_FORMAT;
        }
        if (mkdir(cand, 0777) == 0) {
            if (strlen(cand) + 1 > admin_sz) {
                rmdir(cand);
                return CLEFT_ERR_FORMAT;
            }
            snprintf(admin_dir_out, admin_sz, "%s", cand);
            return CLEFT_OK;
        }
        if (errno != EEXIST) {
            return CLEFT_ERR_IO;
        }
    }
    return CLEFT_ERR_EXISTS;
}

static void extract_commit_subject(cleft_odb *odb, const cleft_oid *commit_oid, char *subj_out, size_t subj_sz) {
    subj_out[0] = '\0';
    cleft_obj_type otype = CLEFT_OBJ_NONE;
    uint8_t *data = NULL;
    size_t len = 0;
    if (cleft_odb_read(odb, commit_oid, &otype, &data, &len) != CLEFT_OK || otype != CLEFT_OBJ_COMMIT) {
        free(data);
        return;
    }
    const uint8_t *sep = NULL;
    for (size_t i = 0; i + 1 < len; i++) {
        if (data[i] == '\n' && data[i + 1] == '\n') {
            sep = data + i + 2;
            break;
        }
    }
    if (sep != NULL) {
        size_t rem = (size_t)((data + len) - sep);
        const uint8_t *nl = memchr(sep, '\n', rem);
        size_t slen = nl != NULL ? (size_t)(nl - sep) : rem;
        if (slen >= subj_sz) {
            slen = subj_sz - 1;
        }
        memcpy(subj_out, sep, slen);
        subj_out[slen] = '\0';
    }
    free(data);
}

static CLEFT_WT_COLD int append_reflog_entry(
    const char *log_file,
    cleft_hash_alg alg,
    const cleft_oid *old_oid,
    const cleft_oid *new_oid,
    const char *msg,
    bool atomic_new
) {
    char parent[CLEFT_PATH_MAX];
    if (cleft_path_dirname(log_file, parent, sizeof(parent)) != CLEFT_OK ||
        cleft_mkdir_p(parent, 0777) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }
    cleft_oid zero;
    memset(&zero, 0, sizeof(zero));
    zero.len = (uint8_t)cleft_oid_rawsz(alg);
    const cleft_oid *oldp = old_oid != NULL ? old_oid : &zero;
    char ohex[CLEFT_OID_MAX_HEXSZ + 1];
    char nhex[CLEFT_OID_MAX_HEXSZ + 1];
    cleft_oid_to_hex(oldp, ohex);
    cleft_oid_to_hex(new_oid, nhex);
    char line[768];
    int n = snprintf(
        line,
        sizeof(line),
        "%s %s cleft <cleft@localhost> %ld +0000\t%s\n",
        ohex,
        nhex,
        (long)time(NULL),
        msg
    );
    if (n < 0 || (size_t)n >= sizeof(line)) {
        return CLEFT_ERR_FORMAT;
    }
    if (atomic_new) {
        return cleft_write_file_atomic(log_file, line, (size_t)n, 0666);
    }
    int fd = open(log_file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    if (fd < 0) {
        return CLEFT_ERR_IO;
    }
    int rc = cleft_write_all(fd, line, (size_t)n);
    if (close(fd) != 0 && rc == CLEFT_OK) {
        rc = CLEFT_ERR_IO;
    }
    return rc;
}

static CLEFT_WT_COLD int write_reflog_head(const char *admin_dir, cleft_hash_alg alg, const cleft_oid *commit_oid, const char *branch_desc) {
    char log_file[CLEFT_PATH_MAX];
    if (cleft_path_join(log_file, sizeof(log_file), admin_dir, "logs/HEAD") != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    char nhex[CLEFT_OID_MAX_HEXSZ + 1];
    cleft_oid_to_hex(commit_oid, nhex);
    char msg[512];
    int n = snprintf(msg, sizeof(msg), "checkout: moving from %s to %s", nhex, branch_desc);
    if (n < 0 || (size_t)n >= sizeof(msg)) {
        return CLEFT_ERR_FORMAT;
    }
    return append_reflog_entry(log_file, alg, NULL, commit_oid, msg, true);
}

static CLEFT_WT_COLD int run_attr_checkout_hybrid(
    const char *wt_git_dir,
    const char *dest_root,
    cleft_plan *plan
) {
    cleft_buf stdin_paths;
    cleft_buf_init(&stdin_paths);
    for (size_t i = 0; i < plan->count; i++) {
        if (plan->entries[i].action == CLEFT_ACT_ATTR_CHECKOUT) {
            if (cleft_buf_append(&stdin_paths, plan->entries[i].path, plan->entries[i].path_len + 1) != CLEFT_OK) {
                cleft_buf_free(&stdin_paths);
                return CLEFT_ERR_NOMEM;
            }
        }
    }
    if (stdin_paths.len == 0) {
        cleft_buf_free(&stdin_paths);
        return CLEFT_OK;
    }
    char gd_arg[CLEFT_PATH_MAX + 16];
    char wt_arg[CLEFT_PATH_MAX + 16];
    snprintf(gd_arg, sizeof(gd_arg), "--git-dir=%s", wt_git_dir);
    snprintf(wt_arg, sizeof(wt_arg), "--work-tree=%s", dest_root);
    const char *argv[] = {gd_arg, wt_arg, "checkout-index", "-f", "--stdin", "-z", NULL};
    int rc = cleft_run_git(dest_root, argv, NULL, NULL, stdin_paths.data, stdin_paths.len);
    cleft_buf_free(&stdin_paths);
    if (rc != 0) {
        return CLEFT_ERR_IO;
    }
    for (size_t i = 0; i < plan->count; i++) {
        cleft_target_entry *te = &plan->entries[i];
        if (te->action == CLEFT_ACT_ATTR_CHECKOUT) {
            char full[CLEFT_PATH_MAX];
            if (cleft_path_join(full, sizeof(full), dest_root, te->path) == CLEFT_OK &&
                lstat(full, &te->out_stat) == 0) {
                te->has_stat = true;
            }
        }
    }
    return CLEFT_OK;
}

static int write_plan_index(
    const char *index_path,
    int index_version,
    cleft_hash_alg alg,
    const cleft_plan *plan
) {
    cleft_index_entry *out = plan->count > 0 ? calloc(plan->count, sizeof(cleft_index_entry)) : NULL;
    if (plan->count > 0 && out == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    for (size_t i = 0; i < plan->count; i++) {
        const cleft_target_entry *te = &plan->entries[i];
        cleft_index_entry *e = &out[i];
        e->mode = te->mode;
        e->oid = te->oid;
        e->path = te->path;
        e->path_len = te->path_len;
        if (te->action == CLEFT_ACT_SKIP_SPARSE) {
            e->ext_flags = CLEFT_CE_EXT_SKIP_WORKTREE;
        } else if (te->has_stat) {
            cleft_index_entry_set_stat(e, &te->out_stat);
            if (te->mode == 0160000u) {
                e->file_size = 0;
            }
        }
    }
    int rc = cleft_index_write(index_path, index_version, alg, out, plan->count, true);
    free(out);
    return rc;
}

static CLEFT_WT_COLD void emit_json_result(
    const char *dest_abs,
    const cleft_oid *commit_oid,
    const char *branch_name,
    bool detached,
    const cleft_stats *stats,
    const char *backend
) {
    char hex[CLEFT_OID_MAX_HEXSZ + 1];
    cleft_oid_to_hex(commit_oid, hex);
    cleft_buf j;
    cleft_buf_init(&j);
    (void)cleft_buf_append_str(&j, "{\"ok\":true,\"backend\":");
    cleft_json_append_escaped(&j, backend);
    (void)cleft_buf_append_str(&j, ",\"path\":");
    cleft_json_append_escaped(&j, dest_abs);
    (void)cleft_buf_append_str(&j, ",\"commit\":");
    cleft_json_append_escaped(&j, hex);
    (void)cleft_buf_append_str(&j, ",\"branch\":");
    if (detached || branch_name[0] == '\0') {
        (void)cleft_buf_append_str(&j, "null");
    } else {
        cleft_json_append_escaped(&j, branch_name);
    }
    (void)cleft_buf_appendf(
        &j,
        ",\"detached\":%s,\"cloned_files\":%llu,\"dir_cloned_subtrees\":%llu,"
        "\"oid_donor_matches\":%llu,\"dedup_cloned_files\":%llu,\"materialized_files\":%llu,"
        "\"symlink_files\":%llu,\"gitlink_entries\":%llu,\"attr_fallback_files\":%llu,"
        "\"zero_byte_files\":%llu,\"skipped_sparse_files\":%llu,\"included_entries\":%llu,"
        "\"fallback_reason\":",
        detached ? "true" : "false",
        (unsigned long long)stats->cloned_files,
        (unsigned long long)stats->dir_cloned_subtrees,
        (unsigned long long)stats->oid_donor_matches,
        (unsigned long long)stats->dedup_cloned_files,
        (unsigned long long)stats->materialized_files,
        (unsigned long long)stats->symlink_files,
        (unsigned long long)stats->gitlink_entries,
        (unsigned long long)stats->attr_fallback_files,
        (unsigned long long)stats->zero_byte_files,
        (unsigned long long)stats->skipped_sparse_files,
        (unsigned long long)stats->included_entries
    );
    if (stats->fallback_reason[0] == '\0') {
        (void)cleft_buf_append_str(&j, "null");
    } else {
        cleft_json_append_escaped(&j, stats->fallback_reason);
    }
    (void)cleft_buf_appendf(
        &j,
        ",\"timings_ms\":{\"preflight\":%.3f,\"plan\":%.3f,\"register\":%.3f,\"materialize\":%.3f,\"index\":%.3f,\"total\":%.3f}}\n",
        stats->ms_preflight,
        stats->ms_plan,
        stats->ms_register,
        stats->ms_materialize,
        stats->ms_index,
        stats->ms_total
    );
    (void)fwrite(j.data, 1, j.len, stdout);
    cleft_buf_free(&j);
}

static bool has_git_env_override(void) {
    for (size_t i = 0; i < 4; i++) {
        const char *v = getenv(k_git_env_vars[i]);
        if (v != NULL && v[0] != '\0') {
            return true;
        }
    }
    return false;
}

static int check_branch_in_use(
    const cleft_repo *repo,
    const cleft_config *cfg,
    const char *full_ref,
    char *holder_out,
    size_t holder_sz
) {
    return cleft_refs_check_branch_checked_out_ex(
        repo->common_dir,
        full_ref,
        !cfg->is_bare,
        holder_out,
        holder_sz
    );
}

static CLEFT_WT_COLD void read_head_symref_branch(
    const char *git_dir,
    char *short_out,
    size_t short_sz,
    char *full_out,
    size_t full_sz
) {
    if (short_out != NULL && short_sz > 0) {
        short_out[0] = '\0';
    }
    if (full_out != NULL && full_sz > 0) {
        full_out[0] = '\0';
    }
    char head_path[CLEFT_PATH_MAX];
    if (cleft_path_join(head_path, sizeof(head_path), git_dir, "HEAD") != CLEFT_OK) {
        return;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(head_path, &raw, &len) != CLEFT_OK) {
        return;
    }
    char buf[CLEFT_PATH_MAX];
    size_t cp = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
    memcpy(buf, raw, cp);
    buf[cp] = '\0';
    free(raw);
    trim_ws_end(buf);
    if (strncmp(buf, "ref:", 4) != 0) {
        return;
    }
    const char *target = buf + 4;
    while (*target == ' ' || *target == '\t') {
        target++;
    }
    if (full_out != NULL && full_sz > 0) {
        snprintf(full_out, full_sz, "%s", target);
    }
    if (short_out != NULL && short_sz > 0 && strncmp(target, "refs/heads/", 11) == 0) {
        snprintf(short_out, short_sz, "%s", target + 11);
    }
}

static CLEFT_WT_COLD bool is_ambiguous_start_point(
    const char *git_dir,
    const char *common_dir,
    cleft_hash_alg alg,
    const char *spec
) {
    if (spec == NULL || spec[0] == '\0' ||
        strcmp(spec, "HEAD") == 0 || strcmp(spec, "@") == 0 ||
        strncmp(spec, "refs/", 5) == 0 ||
        strpbrk(spec, "~^:") != NULL ||
        strstr(spec, "@{") != NULL ||
        strstr(spec, "..") != NULL) {
        return false;
    }
    cleft_oid oid;
    if (strlen(spec) == cleft_oid_hexsz(alg) &&
        cleft_oid_from_hex(spec, strlen(spec), alg, &oid) == CLEFT_OK) {
        return false;
    }
    static const char *const prefixes[6] = {
        "",
        "refs/",
        "refs/tags/",
        "refs/heads/",
        "refs/remotes/",
        "refs/remotes/"
    };
    int found = 0;
    for (int i = 0; i < 6; i++) {
        char cand[CLEFT_PATH_MAX];
        int n = i == 5
            ? snprintf(cand, sizeof(cand), "%s%s/HEAD", prefixes[i], spec)
            : snprintf(cand, sizeof(cand), "%s%s", prefixes[i], spec);
        if (n < 0 || (size_t)n >= sizeof(cand)) {
            continue;
        }
        if (cleft_refs_resolve_ref(git_dir, common_dir, alg, cand, &oid) == CLEFT_OK) {
            found++;
            if (found > 1) {
                return true;
            }
        }
    }
    return false;
}

static CLEFT_WT_COLD bool has_dwim_remote_branch(const char *repo_cwd, const char *branch, const char *default_remote) {
    if (branch == NULL || branch[0] == '\0' || branch[0] == '/' || strncmp(branch, "refs/", 5) == 0) {
        return false;
    }
    char def_ref[CLEFT_PATH_MAX];
    size_t def_len = 0;
    if (default_remote != NULL && default_remote[0] != '\0') {
        int dn = snprintf(def_ref, sizeof(def_ref), "refs/remotes/%s/%s", default_remote, branch);
        if (dn > 0 && (size_t)dn < sizeof(def_ref)) {
            def_len = (size_t)dn;
        }
    }
    cleft_buf out;
    cleft_buf_init(&out);
    const char *argv[] = {"for-each-ref", "--format=%(refname)", "refs/remotes", NULL};
    int matches = 0;
    bool default_matched = false;
    if (cleft_run_git(repo_cwd, argv, &out, NULL, NULL, 0) == 0 && out.len > 0) {
        size_t blen = strlen(branch);
        size_t i = 0;
        while (i < out.len) {
            size_t s = i;
            while (i < out.len && out.data[i] != '\n') {
                i++;
            }
            size_t l = i - s;
            if (i < out.len) {
                i++;
            }
            const char *line = out.data + s;
            if (def_len > 0 && l == def_len && memcmp(line, def_ref, def_len) == 0) {
                default_matched = true;
            }
            if (l > 13 && memcmp(line, "refs/remotes/", 13) == 0) {
                const char *rest = line + 13;
                size_t rlen = l - 13;
                const char *slash = memchr(rest, '/', rlen);
                if (slash != NULL) {
                    size_t tail_len = (size_t)((rest + rlen) - (slash + 1));
                    if (tail_len == blen && memcmp(slash + 1, branch, blen) == 0) {
                        matches++;
                    }
                }
            }
        }
    }
    cleft_buf_free(&out);
    return matches == 1 || default_matched;
}

static CLEFT_WT_COLD bool ci_eq_n(const char *a, size_t alen, const char *b) {
    size_t blen = strlen(b);
    if (alen != blen) {
        return false;
    }
    for (size_t i = 0; i < alen; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static CLEFT_WT_COLD void copy_worktree_config_filtered(const char *src_path, const char *dst_path) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(src_path, &raw, &len) != CLEFT_OK) {
        return;
    }
    cleft_buf out;
    cleft_buf_init(&out);
    bool in_core = false;
    bool skip_cont = false;
    size_t i = 0;
    while (i < len) {
        size_t start = i;
        while (i < len && raw[i] != '\n') {
            i++;
        }
        if (i < len) {
            i++;
        }
        size_t l = i - start;
        if (skip_cont) {
            size_t t = l;
            while (t > 0 && (raw[start + t - 1] == '\n' || raw[start + t - 1] == '\r')) {
                t--;
            }
            skip_cont = t > 0 && raw[start + t - 1] == '\\';
            continue;
        }
        size_t p = start;
        while (p < start + l && (raw[p] == ' ' || raw[p] == '\t')) {
            p++;
        }
        if (p < start + l && raw[p] == '[') {
            p++;
            size_t s0 = p;
            while (p < start + l && raw[p] != ']' && raw[p] != ' ' && raw[p] != '\t' && raw[p] != '\n' && raw[p] != '"') {
                p++;
            }
            size_t sl = p - s0;
            while (p < start + l && (raw[p] == ' ' || raw[p] == '\t')) {
                p++;
            }
            bool has_sub = (p < start + l && raw[p] == '"');
            in_core = !has_sub && ci_eq_n((const char *)(raw + s0), sl, "core");
        } else if (in_core && p < start + l && raw[p] != '#' && raw[p] != ';' && raw[p] != '\n' && raw[p] != '\r') {
            size_t k0 = p;
            while (p < start + l && raw[p] != '=' && raw[p] != ' ' && raw[p] != '\t' && raw[p] != '\n' && raw[p] != '\r' && raw[p] != '#' && raw[p] != ';') {
                p++;
            }
            size_t kl = p - k0;
            bool is_wt_key = ci_eq_n((const char *)(raw + k0), kl, "worktree");
            bool is_bare_key = !is_wt_key && ci_eq_n((const char *)(raw + k0), kl, "bare");
            bool strip_line = is_wt_key;
            if (is_bare_key) {
                while (p < start + l && (raw[p] == ' ' || raw[p] == '\t')) {
                    p++;
                }
                if (p < start + l && raw[p] == '=') {
                    p++;
                    while (p < start + l && (raw[p] == ' ' || raw[p] == '\t')) {
                        p++;
                    }
                    char vbuf[64];
                    size_t vl = 0;
                    bool in_q = false;
                    while (p < start + l && raw[p] != '\n' && raw[p] != '\r') {
                        if (!in_q && (raw[p] == '#' || raw[p] == ';')) {
                            break;
                        }
                        if (raw[p] == '"') {
                            in_q = !in_q;
                            p++;
                            continue;
                        }
                        if (vl + 1 < sizeof(vbuf)) {
                            vbuf[vl++] = (char)raw[p];
                        }
                        p++;
                    }
                    while (!in_q && vl > 0 && (vbuf[vl - 1] == ' ' || vbuf[vl - 1] == '\t')) {
                        vl--;
                    }
                    vbuf[vl] = '\0';
                    strip_line = cleft_config_parse_bool(vbuf, true);
                } else {
                    strip_line = true;
                }
            }
            if (strip_line) {
                size_t t = l;
                while (t > 0 && (raw[start + t - 1] == '\n' || raw[start + t - 1] == '\r')) {
                    t--;
                }
                skip_cont = t > 0 && raw[start + t - 1] == '\\';
                continue;
            }
        }
        (void)cleft_buf_append(&out, raw + start, l);
    }
    free(raw);
    if (out.len > 0) {
        (void)cleft_write_file_atomic(dst_path, out.data, out.len, 0666);
    }
    cleft_buf_free(&out);
}

static CLEFT_WT_COLD void canonicalize_path_best(const char *path, char *out, size_t out_sz) {
    char cur[CLEFT_PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", path);
    size_t clen = strlen(cur);
    while (clen > 1 && cur[clen - 1] == '/') {
        cur[--clen] = '\0';
    }
    char resolved[CLEFT_PATH_MAX];
    if (cleft_path_realpath(cur, resolved, sizeof(resolved)) == CLEFT_OK) {
        snprintf(out, out_sz, "%s", resolved);
        return;
    }
    char prefix[CLEFT_PATH_MAX];
    snprintf(prefix, sizeof(prefix), "%s", cur);
    for (;;) {
        char parent[CLEFT_PATH_MAX];
        if (cleft_path_dirname(prefix, parent, sizeof(parent)) != CLEFT_OK || strcmp(parent, prefix) == 0) {
            snprintf(out, out_sz, "%s", cur);
            return;
        }
        if (cleft_path_realpath(parent, resolved, sizeof(resolved)) == CLEFT_OK) {
            const char *rest = cur + strlen(parent);
            while (*rest == '/') {
                rest++;
            }
            if (*rest == '\0') {
                snprintf(out, out_sz, "%s", resolved);
            } else if (cleft_path_join(out, out_sz, resolved, rest) != CLEFT_OK) {
                snprintf(out, out_sz, "%s", cur);
            }
            return;
        }
        snprintf(prefix, sizeof(prefix), "%s", parent);
    }
}

static CLEFT_WT_COLD int check_existing_registered_worktree(
    const char *common_dir,
    const char *canon_dest,
    bool *is_locked_out
) {
    *is_locked_out = false;
    char wts_dir[CLEFT_PATH_MAX];
    if (cleft_path_join(wts_dir, sizeof(wts_dir), common_dir, "worktrees") != CLEFT_OK) {
        return CLEFT_OK;
    }
    DIR *d = opendir(wts_dir);
    if (d == NULL) {
        return CLEFT_OK;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        char admin[CLEFT_PATH_MAX];
        char gd_file[CLEFT_PATH_MAX];
        if (cleft_path_join(admin, sizeof(admin), wts_dir, ent->d_name) != CLEFT_OK ||
            cleft_path_join(gd_file, sizeof(gd_file), admin, "gitdir") != CLEFT_OK) {
            continue;
        }
        uint8_t *raw = NULL;
        size_t len = 0;
        if (cleft_read_entire_file(gd_file, &raw, &len) != CLEFT_OK) {
            continue;
        }
        char gd[CLEFT_PATH_MAX];
        size_t cp = len < sizeof(gd) - 1 ? len : sizeof(gd) - 1;
        memcpy(gd, raw, cp);
        gd[cp] = '\0';
        free(raw);
        trim_ws_end(gd);
        char full_gd[CLEFT_PATH_MAX];
        if (gd[0] == '/') {
            snprintf(full_gd, sizeof(full_gd), "%s", gd);
        } else if (cleft_path_join(full_gd, sizeof(full_gd), admin, gd) != CLEFT_OK) {
            continue;
        }
        char wt_root[CLEFT_PATH_MAX];
        if (cleft_path_dirname(full_gd, wt_root, sizeof(wt_root)) != CLEFT_OK) {
            continue;
        }
        char canon_wt[CLEFT_PATH_MAX];
        canonicalize_path_best(wt_root, canon_wt, sizeof(canon_wt));
        if (strcmp(canon_wt, canon_dest) == 0) {
            char lock_p[CLEFT_PATH_MAX];
            struct stat lst;
            if (cleft_path_join(lock_p, sizeof(lock_p), admin, "locked") == CLEFT_OK &&
                lstat(lock_p, &lst) == 0) {
                *is_locked_out = true;
            }
            closedir(d);
            return CLEFT_ERR_EXISTS;
        }
    }
    closedir(d);
    return CLEFT_OK;
}

static CLEFT_WT_COLD int acquire_wt_lock(const char *common_dir, char *lock_path, size_t lock_sz) {
    if (cleft_path_join(lock_path, lock_sz, common_dir, "cleft-worktree.lock") != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    for (int attempt = 0; attempt < 2500; attempt++) {
        int fd = open(lock_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
        if (fd >= 0) {
            char pbuf[32];
            int n = snprintf(pbuf, sizeof(pbuf), "%ld\n", (long)getpid());
            if (n > 0) {
                (void)cleft_write_all(fd, pbuf, (size_t)n);
            }
            close(fd);
            return CLEFT_OK;
        }
        if (errno != EEXIST) {
            return CLEFT_ERR_IO;
        }
        if ((attempt & 31) == 31) {
            uint8_t *raw = NULL;
            size_t len = 0;
            if (cleft_read_entire_file(lock_path, &raw, &len) == CLEFT_OK) {
                char pbuf[32];
                size_t cp = len < sizeof(pbuf) - 1 ? len : sizeof(pbuf) - 1;
                memcpy(pbuf, raw, cp);
                pbuf[cp] = '\0';
                free(raw);
                long holder_pid = strtol(pbuf, NULL, 10);
                if (holder_pid > 0 && kill((pid_t)holder_pid, 0) < 0 && errno == ESRCH) {
                    (void)unlink(lock_path);
                    continue;
                }
            }
        }
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 2000000L;
        nanosleep(&ts, NULL);
    }
    return CLEFT_ERR_IO;
}

static int find_existing_ancestor_dir(const char *path, char *out, size_t out_sz, struct stat *st_out) {
    char cur[CLEFT_PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", path);
    for (;;) {
        struct stat st;
        if (stat(cur, &st) == 0) {
            if (!S_ISDIR(st.st_mode)) {
                return CLEFT_ERR_IO;
            }
            if (strlen(cur) + 1 > out_sz) {
                return CLEFT_ERR_FORMAT;
            }
            snprintf(out, out_sz, "%s", cur);
            *st_out = st;
            return CLEFT_OK;
        }
        if (strcmp(cur, "/") == 0) {
            return CLEFT_ERR_NOTFOUND;
        }
        char parent[CLEFT_PATH_MAX];
        if (cleft_path_dirname(cur, parent, sizeof(parent)) != CLEFT_OK || strcmp(parent, cur) == 0) {
            return CLEFT_ERR_NOTFOUND;
        }
        snprintf(cur, sizeof(cur), "%s", parent);
    }
}

static CLEFT_WT_COLD int run_git_clean_env(const char *cwd, const char *const *argv, cleft_buf *stdout_buf) {
    char *saved[4] = {NULL, NULL, NULL, NULL};
    for (size_t i = 0; i < 4; i++) {
        const char *v = getenv(k_git_env_vars[i]);
        if (v != NULL) {
            saved[i] = strdup(v);
            unsetenv(k_git_env_vars[i]);
        }
    }
    int rc = cleft_run_git(cwd, argv, stdout_buf, NULL, NULL, 0);
    for (size_t i = 0; i < 4; i++) {
        if (saved[i] != NULL) {
            setenv(k_git_env_vars[i], saved[i], 1);
            free(saved[i]);
        }
    }
    return rc;
}

static CLEFT_WT_COLD __attribute__((noinline)) void emit_json_error(const char *backend, int exit_code, const char *reason, const char *err) {
    cleft_buf j;
    cleft_buf_init(&j);
    (void)cleft_buf_appendf(&j, "{\"ok\":false,\"backend\":\"%s\",\"exit_code\":%d,\"fallback_reason\":", backend, exit_code);
    if (reason == NULL) {
        (void)cleft_buf_append_str(&j, "null");
    } else {
        cleft_json_append_escaped(&j, reason);
    }
    (void)cleft_buf_append_str(&j, ",\"error\":");
    cleft_json_append_escaped(&j, err);
    (void)cleft_buf_append_str(&j, "}\n");
    (void)fwrite(j.data, 1, j.len, stdout);
    cleft_buf_free(&j);
}

static CLEFT_WT_COLD int delegate_git_worktree_add(const cleft_add_opts *opts, const char *reason, double t_start) {
    if (opts->require_cow) {
        if (opts->json_output) {
            char msg[320];
            snprintf(msg, sizeof(msg), "--require-cow: refusing fallback to git worktree add (%s)", reason);
            emit_json_error("cleft", 128, reason, msg);
        } else {
            fprintf(stderr, "fatal: --require-cow: refusing fallback to git worktree add (%s)\n", reason);
        }
        return 128;
    }
    const char **argv = malloc(((size_t)opts->orig_argc + 3) * sizeof(const char *));
    if (argv == NULL) {
        return 1;
    }
    size_t k = 0;
    argv[k++] = "git";
    argv[k++] = "worktree";
    for (int i = 1; i < opts->orig_argc; i++) {
        const char *a = opts->orig_argv[i];
        if (strcmp(a, "--json") == 0 ||
            strcmp(a, "--include") == 0 ||
            strcmp(a, "--no-include") == 0 ||
            strcmp(a, "--require-cow") == 0 ||
            strncmp(a, "--verify=", 9) == 0 ||
            strncmp(a, "--index-version=", 16) == 0) {
            continue;
        }
        if (strcmp(a, "--verify") == 0 || strcmp(a, "--index-version") == 0) {
            i++;
            continue;
        }
        argv[k++] = a;
    }
    argv[k] = NULL;
    if (!opts->json_output) {
        execvp("git", (char *const *)argv);
        perror("execvp git");
        free(argv);
        return 127;
    }
    cleft_buf out_b;
    cleft_buf err_b;
    cleft_buf_init(&out_b);
    cleft_buf_init(&err_b);
    int rc = cleft_run_git(NULL, argv + 1, &out_b, &err_b, NULL, 0);
    free(argv);
    if (rc != 0) {
        emit_json_error("git", rc, reason, err_b.len > 0 ? err_b.data : "git worktree add failed");
        cleft_buf_free(&out_b);
        cleft_buf_free(&err_b);
        return rc;
    }
    cleft_buf_free(&out_b);
    cleft_buf_free(&err_b);
    cleft_stats st;
    memset(&st, 0, sizeof(st));
    st.ms_total = cleft_now_ms() - t_start;
    snprintf(st.fallback_reason, sizeof(st.fallback_reason), "%s", reason);
    char dest_abs[CLEFT_PATH_MAX];
    if (cleft_path_realpath(opts->dest_path, dest_abs, sizeof(dest_abs)) != CLEFT_OK) {
        snprintf(dest_abs, sizeof(dest_abs), "%s", opts->dest_path);
    }
    cleft_oid head_oid;
    memset(&head_oid, 0, sizeof(head_oid));
    head_oid.len = CLEFT_OID_SHA1_RAWSZ;
    char branch_name[CLEFT_PATH_MAX] = {0};
    bool is_detached = opts->detach;
    cleft_buf rev_out;
    cleft_buf_init(&rev_out);
    const char *rev_argv[] = {"rev-parse", "--verify", "-q", "HEAD", NULL};
    if (run_git_clean_env(dest_abs, rev_argv, &rev_out) == 0 && rev_out.len > 0) {
        trim_ws_end(rev_out.data);
        size_t hlen = strlen(rev_out.data);
        cleft_hash_alg alg = hlen == CLEFT_OID_MAX_HEXSZ ? CLEFT_HASH_SHA256 : CLEFT_HASH_SHA1;
        if (cleft_oid_from_hex(rev_out.data, hlen, alg, &head_oid) != CLEFT_OK) {
            head_oid.len = (uint8_t)cleft_oid_rawsz(alg);
        }
    }
    cleft_buf_free(&rev_out);
    cleft_buf sym_out;
    cleft_buf_init(&sym_out);
    const char *sym_argv[] = {"symbolic-ref", "--short", "-q", "HEAD", NULL};
    if (run_git_clean_env(dest_abs, sym_argv, &sym_out) == 0 && sym_out.len > 0) {
        trim_ws_end(sym_out.data);
        snprintf(branch_name, sizeof(branch_name), "%s", sym_out.data);
        is_detached = false;
    } else {
        is_detached = true;
    }
    cleft_buf_free(&sym_out);
    emit_json_result(dest_abs, &head_oid, branch_name, is_detached, &st, "git");
    return 0;
}

CLEFT_WT_COLD int cleft_cmd_add(const cleft_add_opts *opts) {
    double t_start = cleft_now_ms();
    cleft_bump_nofile();

    if (opts->dest_path == NULL || opts->dest_path[0] == '\0') {
        fprintf(stderr, "fatal: missing worktree path\n");
        return 128;
    }
    if (opts->detach && opts->new_branch != NULL) {
        fprintf(stderr, "fatal: options '-b', '-B', and '--detach' cannot be used together\n");
        return 128;
    }
    if (has_git_env_override()) {
        return delegate_git_worktree_add(opts, "git_env_override", t_start);
    }
    const char *attr_src_env = getenv("GIT_ATTR_SOURCE");
    if (attr_src_env != NULL && attr_src_env[0] != '\0') {
        return delegate_git_worktree_add(opts, "attr_source", t_start);
    }
    if (opts->no_checkout || opts->orphan || opts->track_explicit || opts->guess_remote_explicit) {
        return delegate_git_worktree_add(opts, "flag_delegated", t_start);
    }
    if (opts->commit_ish != NULL &&
        (strcmp(opts->commit_ish, "-") == 0 || strstr(opts->commit_ish, "@{") != NULL)) {
        return delegate_git_worktree_add(opts, "prev_branch_syntax", t_start);
    }
    if (opts->new_branch != NULL &&
        (strcmp(opts->new_branch, "-") == 0 || strstr(opts->new_branch, "@{") != NULL)) {
        return delegate_git_worktree_add(opts, "prev_branch_target", t_start);
    }

    cleft_repo repo;
    if (cleft_repo_discover(NULL, &repo) != CLEFT_OK) {
        fprintf(stderr, "fatal: not a git repository (or any of the parent directories): .git\n");
        return 128;
    }

    const char *repo_cwd = repo.is_bare ? repo.git_dir : repo.top_level;

    char source_head_branch[CLEFT_PATH_MAX];
    char source_head_full_ref[CLEFT_PATH_MAX];
    read_head_symref_branch(
        repo.git_dir,
        source_head_branch,
        sizeof(source_head_branch),
        source_head_full_ref,
        sizeof(source_head_full_ref)
    );

    cleft_config src_cfg;
    cleft_config_extra src_extra;
    (void)cleft_config_load_ex(
        repo.git_dir,
        repo.common_dir,
        repo_cwd,
        source_head_branch[0] != '\0' ? source_head_branch : NULL,
        &src_cfg,
        &src_extra
    );
    if (src_cfg.has_promisor) {
        return delegate_git_worktree_add(opts, "promisor_repo", t_start);
    }
    if (src_cfg.has_config_hooks) {
        return delegate_git_worktree_add(opts, "config_hooks", t_start);
    }
    if (src_cfg.has_reftable) {
        return delegate_git_worktree_add(opts, "reftable_repo", t_start);
    }
    if (src_extra.shared_repository) {
        return delegate_git_worktree_add(opts, "shared_repository", t_start);
    }
    if (src_extra.has_attr_tree) {
        return delegate_git_worktree_add(opts, "attr_tree", t_start);
    }
    if (src_extra.has_worktree_rel_include) {
        return delegate_git_worktree_add(opts, "worktree_rel_include", t_start);
    }
    if (src_cfg.has_include_if && (src_extra.has_onbranch_include || src_extra.has_gitdir_include)) {
        return delegate_git_worktree_add(opts, "include_if_onbranch", t_start);
    }
    if (hook_exists_exec(&src_cfg, repo.common_dir, repo_cwd, "post-index-change", NULL, 0) ||
        hook_exists_exec(&src_cfg, repo.common_dir, repo_cwd, "reference-transaction", NULL, 0)) {
        return delegate_git_worktree_add(opts, "hook_delegated", t_start);
    }
    cleft_config cfg = src_cfg;
    cleft_config_extra cfg_extra = src_extra;

    char dest_abs[CLEFT_PATH_MAX];
    if (cleft_path_make_abs(opts->dest_path, dest_abs, sizeof(dest_abs)) != CLEFT_OK) {
        fprintf(stderr, "fatal: invalid destination path\n");
        return 128;
    }

    struct stat dst_st;
    if (lstat(dest_abs, &dst_st) == 0) {
        return delegate_git_worktree_add(opts, "existing_destination", t_start);
    }

    char canon_check[CLEFT_PATH_MAX];
    canonicalize_path_best(dest_abs, canon_check, sizeof(canon_check));
    bool reg_locked = false;
    if (check_existing_registered_worktree(repo.common_dir, canon_check, &reg_locked) != CLEFT_OK) {
        if (reg_locked && opts->force < 2) {
            fprintf(stderr, "fatal: '%s' is a missing but locked worktree;\nuse 'add -f -f' to override, or 'unlock' and 'prune' or 'remove' to clear\n", opts->dest_path);
            return 128;
        }
        if (!reg_locked && opts->force < 1) {
            fprintf(stderr, "fatal: '%s' is a missing but already registered worktree;\nuse 'add -f' to override, or 'prune' or 'remove' to clear\n", opts->dest_path);
            return 128;
        }
        return delegate_git_worktree_add(opts, "missing_registered_worktree", t_start);
    }

    char dest_parent[CLEFT_PATH_MAX];
    if (cleft_path_dirname(dest_abs, dest_parent, sizeof(dest_parent)) != CLEFT_OK) {
        fprintf(stderr, "fatal: invalid destination parent\n");
        return 128;
    }

    char probe_dest_dir[CLEFT_PATH_MAX];
    struct stat dest_parent_st;
    if (find_existing_ancestor_dir(dest_parent, probe_dest_dir, sizeof(probe_dest_dir), &dest_parent_st) != CLEFT_OK) {
        return delegate_git_worktree_add(opts, "dest_parent_stat", t_start);
    }

    cleft_donor_wt donors[MAX_DONORS];
    size_t donor_count = load_donors(&repo, &cfg, dest_parent_st.st_dev, cfg.hash_alg, donors);
    if (repo.is_bare && donor_count == 0) {
        free_donors(donors, donor_count);
        return delegate_git_worktree_add(opts, "bare_repo_no_donor", t_start);
    }

    const char *probe_donor_dir = donor_count > 0 ? donors[0].root_dir : repo_cwd;
    cleft_cow_probe_result probe;
#if defined(__APPLE__)
    if (!cleft_cow_probe_fast(probe_donor_dir, probe_dest_dir, &probe)) {
        (void)cleft_cow_probe(probe_donor_dir, probe_dest_dir, &probe);
    }
#else
    (void)cleft_cow_probe(probe_donor_dir, probe_dest_dir, &probe);
#endif
    const char *allow_copy = getenv("CLEFT_ALLOW_COPY_FALLBACK");
    if (!probe.supported && (opts->require_cow || !(allow_copy != NULL && strcmp(allow_copy, "1") == 0))) {
        free_donors(donors, donor_count);
        return delegate_git_worktree_add(opts, probe.detail[0] != '\0' ? probe.detail : "cow_unsupported", t_start);
    }

    bool relative = opts->relative_paths_explicit ? opts->relative_paths_value : cfg.relative_worktrees;
    bool delegate_reg = relative;

    cleft_stats stats;
    memset(&stats, 0, sizeof(stats));
    double t_after_preflight = cleft_now_ms();
    stats.ms_preflight = t_after_preflight - t_start;

    cleft_odb odb;
    if (cleft_odb_open(&odb, repo.common_dir, cfg.hash_alg) != CLEFT_OK) {
        free_donors(donors, donor_count);
        return delegate_git_worktree_add(opts, "odb_open_failed", t_start);
    }

    const char *odb_del_reason = NULL;
    if (odb.has_promisor_pack) {
        odb_del_reason = "promisor_repo";
        goto odb_delegate;
    }

    cleft_oid head_commit;
    cleft_oid head_tree;
    bool have_head = false;
    if (cleft_refs_read_head(repo.git_dir, repo.common_dir, cfg.hash_alg, &head_commit, NULL, 0) == CLEFT_OK &&
        cleft_refs_commit_tree(&odb, &head_commit, &head_tree, NULL, NULL) == CLEFT_OK) {
        have_head = true;
    }

    bool detach = opts->detach;
    bool create_new_branch = false;
    bool overwrite_branch = false;
    char target_full_ref[CLEFT_PATH_MAX] = {0};
    char target_short_branch[CLEFT_PATH_MAX] = {0};
    const char *spec = opts->commit_ish != NULL ? opts->commit_ish : "HEAD";

    if (!have_head && !detach && opts->commit_ish == NULL) {
        odb_del_reason = "unborn_head";
        goto odb_delegate;
    }

    if (opts->new_branch != NULL) {
        detach = false;
        create_new_branch = true;
        overwrite_branch = opts->force_branch;
        snprintf(target_short_branch, sizeof(target_short_branch), "%s", opts->new_branch);
        snprintf(target_full_ref, sizeof(target_full_ref), "refs/heads/%s", opts->new_branch);
    } else if (!detach && opts->commit_ish == NULL) {
        const char *bname = path_basename_ptr(dest_abs);
        snprintf(target_short_branch, sizeof(target_short_branch), "%s", bname);
        snprintf(target_full_ref, sizeof(target_full_ref), "refs/heads/%s", bname);
        if (cleft_refs_branch_exists(repo.common_dir, target_full_ref)) {
            create_new_branch = false;
            spec = target_full_ref;
        } else if (src_extra.guess_remote) {
            odb_del_reason = "guess_remote";
            goto odb_delegate;
        } else {
            create_new_branch = true;
            spec = "HEAD";
        }
    } else if (!detach && opts->commit_ish != NULL &&
               strncmp(opts->commit_ish, "refs/", 5) != 0 &&
               cleft_refs_branch_exists(repo.common_dir, opts->commit_ish)) {
        snprintf(target_short_branch, sizeof(target_short_branch), "%s", opts->commit_ish);
        snprintf(target_full_ref, sizeof(target_full_ref), "refs/heads/%s", opts->commit_ish);
        spec = target_full_ref;
    }

    if (create_new_branch && !cleft_refs_is_valid_branch_name(target_short_branch)) {
        fprintf(stderr, "fatal: '%s' is not a valid branch name\n", target_short_branch);
        goto odb_fail_128;
    }

    if (opts->new_branch != NULL && opts->commit_ish != NULL &&
        is_ambiguous_start_point(repo.git_dir, repo.common_dir, cfg.hash_alg, opts->commit_ish)) {
        fprintf(stderr, "fatal: ambiguous object name: '%s'\n", opts->commit_ish);
        free_donors(donors, donor_count);
        cleft_odb_close(&odb);
        return 255;
    }

    cleft_oid target_commit;
    cleft_oid target_tree;
    char resolved_branch_ref[CLEFT_PATH_MAX] = {0};
    if (cleft_refs_resolve_commitish(
            repo.git_dir,
            repo.common_dir,
            repo_cwd,
            &odb,
            spec,
            &target_commit,
            &target_tree,
            resolved_branch_ref,
            sizeof(resolved_branch_ref)) != CLEFT_OK) {
        if (opts->new_branch == NULL && !detach && opts->commit_ish != NULL &&
            (src_extra.has_custom_fetch ||
             has_dwim_remote_branch(repo_cwd, opts->commit_ish, src_extra.default_remote))) {
            odb_del_reason = "guess_remote";
            goto odb_delegate;
        }
        fprintf(stderr, "fatal: invalid reference: %s\n", spec);
        goto odb_fail_128;
    }

    if (opts->new_branch == NULL && !detach && opts->commit_ish != NULL && target_full_ref[0] == '\0') {
        if (strncmp(resolved_branch_ref, "refs/heads/", 11) == 0 &&
            strcmp(resolved_branch_ref + 11, opts->commit_ish) == 0) {
            snprintf(target_full_ref, sizeof(target_full_ref), "%s", resolved_branch_ref);
            snprintf(target_short_branch, sizeof(target_short_branch), "%s", resolved_branch_ref + 11);
        } else {
            detach = true;
        }
    }

    if (create_new_branch && !(opts->track_explicit && !opts->track_value)) {
        if (src_extra.auto_setup_merge == CLEFT_ASM_INHERIT) {
            odb_del_reason = "auto_setup_merge_inherit";
            goto odb_delegate;
        }
        if (src_extra.has_custom_fetch &&
            src_extra.auto_setup_merge != CLEFT_ASM_FALSE &&
            strncmp(resolved_branch_ref, "refs/remotes/", 13) == 0) {
            odb_del_reason = "custom_fetch_tracking";
            goto odb_delegate;
        }
    }

    char planned_admin[CLEFT_PATH_MAX] = {0};
    if (src_extra.has_onbranch_include || src_extra.has_gitdir_include) {
        const char *match_gd = repo.git_dir;
        if (plan_unique_admin_dir(repo.common_dir, path_basename_ptr(dest_abs), planned_admin, sizeof(planned_admin)) == CLEFT_OK) {
            match_gd = planned_admin;
        }
        (void)cleft_config_load_target(
            repo.git_dir,
            match_gd,
            repo.common_dir,
            repo_cwd,
            (!detach && target_short_branch[0] != '\0') ? target_short_branch : NULL,
            &cfg,
            &cfg_extra
        );
        if (cfg.has_promisor || cfg.has_config_hooks || cfg.has_reftable || cfg.has_include_if ||
            cfg_extra.shared_repository || cfg_extra.has_attr_tree || cfg_extra.has_worktree_rel_include ||
            hook_exists_exec(&cfg, repo.common_dir, repo_cwd, "post-index-change", NULL, 0) ||
            hook_exists_exec(&cfg, repo.common_dir, repo_cwd, "reference-transaction", NULL, 0)) {
            odb_del_reason = "branch_config_delegated";
            goto odb_delegate;
        }
    }

    if (!detach && target_full_ref[0] != '\0') {
        if (cleft_refs_is_symref(repo.common_dir, target_full_ref)) {
            odb_del_reason = "symref_branch";
            goto odb_delegate;
        }
        if (create_new_branch) {
            if (cleft_refs_has_df_conflict(repo.common_dir, target_full_ref)) {
                fprintf(stderr, "fatal: cannot lock ref '%s': ref conflict\n", target_full_ref);
                goto odb_fail_128;
            }
            if (!overwrite_branch && cleft_refs_branch_exists(repo.common_dir, target_full_ref)) {
                fprintf(stderr, "fatal: a branch named '%s' already exists\n", target_short_branch);
                goto odb_fail_128;
            }
        }
        if (overwrite_branch || opts->force == 0) {
            char holder[CLEFT_PATH_MAX];
            if (check_branch_in_use(&repo, &cfg, target_full_ref, holder, sizeof(holder)) != CLEFT_OK) {
                fprintf(
                    stderr,
                    overwrite_branch
                        ? "fatal: cannot force update the branch '%s' used by worktree at '%s'\n"
                        : "fatal: '%s' is already used by worktree at '%s'\n",
                    target_short_branch,
                    holder
                );
                goto odb_fail_128;
            }
        }
    }

    cleft_plan plan;
    int rc = cleft_plan_build(
        &cfg,
        &odb,
        repo.common_dir,
        repo.git_dir,
        repo_cwd,
        have_head ? &head_tree : NULL,
        &target_commit,
        &target_tree,
        donors,
        donor_count,
        &plan
    );
    if (rc != CLEFT_OK) {
        odb_del_reason = "plan_build_fallback";
        goto odb_delegate;
    }

    if (cfg.hooks_path[0] != '\0' && cfg.hooks_path[0] != '/') {
        const char *hp = cfg.hooks_path;
        while (hp[0] == '.' && hp[1] == '/') {
            hp += 2;
        }
        bool is_dot = hp[0] == '\0' || (hp[0] == '.' && hp[1] == '\0');
        char h1[CLEFT_PATH_MAX];
        char h2[CLEFT_PATH_MAX];
        bool ok1 = is_dot ? (snprintf(h1, sizeof(h1), "post-index-change") > 0)
                          : (cleft_path_join(h1, sizeof(h1), hp, "post-index-change") == CLEFT_OK);
        bool ok2 = is_dot ? (snprintf(h2, sizeof(h2), "reference-transaction") > 0)
                          : (cleft_path_join(h2, sizeof(h2), hp, "reference-transaction") == CLEFT_OK);
        for (size_t pi = 0; pi < plan.count; pi++) {
            const cleft_target_entry *pe = &plan.entries[pi];
            if ((pe->mode & 0111u) == 0 && !S_ISLNK(pe->mode)) {
                continue;
            }
            if ((ok1 && strcmp(pe->path, h1) == 0) || (ok2 && strcmp(pe->path, h2) == 0)) {
                cleft_plan_free(&plan);
                odb_del_reason = "target_tree_hook";
                goto odb_delegate;
            }
        }
    }

    if (cleft_mkdir_p(dest_parent, 0777) != CLEFT_OK) {
        cleft_plan_free(&plan);
        free_donors(donors, donor_count);
        cleft_odb_close(&odb);
        fprintf(stderr, "fatal: could not create parent directory '%s'\n", dest_parent);
        return 128;
    }

    char real_parent[CLEFT_PATH_MAX];
    if (cleft_path_realpath(dest_parent, real_parent, sizeof(real_parent)) == CLEFT_OK) {
        const char *base = path_basename_ptr(dest_abs);
        char canon_dest[CLEFT_PATH_MAX];
        if (base != NULL && base[0] != '\0' &&
            cleft_path_join(canon_dest, sizeof(canon_dest), real_parent, base) == CLEFT_OK) {
            snprintf(dest_parent, sizeof(dest_parent), "%s", real_parent);
            snprintf(dest_abs, sizeof(dest_abs), "%s", canon_dest);
        }
    }

    double t_after_plan = cleft_now_ms();
    stats.ms_plan = t_after_plan - t_after_preflight;

    g_cleft_cancel = 0;
    struct sigaction sa;
    struct sigaction old_int;
    struct sigaction old_term;
    struct sigaction old_hup;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = cleft_sig_handler;
    sigaction(SIGINT, &sa, &old_int);
    sigaction(SIGTERM, &sa, &old_term);
    sigaction(SIGHUP, &sa, &old_hup);

    char admin_dir[CLEFT_PATH_MAX] = {0};
    char wt_lock_path[CLEFT_PATH_MAX] = {0};
    bool wt_lock_held = false;
    bool branch_created = false;
    bool dest_created = false;
    bool admin_created = false;
    int fail_exit_code = 0;
    const char *cleanup_del_reason = "materialize_fallback";

    if (delegate_reg) {
        char target_hex[CLEFT_OID_MAX_HEXSZ + 1];
        cleft_oid_to_hex(&target_commit, target_hex);
        const char *reg_argv[24];
        size_t rk = 0;
        reg_argv[rk++] = "worktree";
        reg_argv[rk++] = "add";
        reg_argv[rk++] = "--no-checkout";
        if (opts->quiet || opts->json_output) {
            reg_argv[rk++] = "-q";
        }
        if (opts->relative_paths_explicit) {
            reg_argv[rk++] = relative ? "--relative-paths" : "--no-relative-paths";
        }
        for (int f = 0; f < opts->force && f < 2; f++) {
            reg_argv[rk++] = "-f";
        }
        if (opts->lock) {
            reg_argv[rk++] = "--lock";
            if (opts->lock_reason != NULL) {
                reg_argv[rk++] = "--reason";
                reg_argv[rk++] = opts->lock_reason;
            }
        }
        if (detach) {
            reg_argv[rk++] = "--detach";
        } else {
            reg_argv[rk++] = "--no-guess-remote";
            if (create_new_branch) {
                reg_argv[rk++] = overwrite_branch ? "-B" : "-b";
                reg_argv[rk++] = target_short_branch;
            }
        }
        reg_argv[rk++] = "--";
        reg_argv[rk++] = dest_abs;
        reg_argv[rk++] = (detach || create_new_branch) ? target_hex : target_short_branch;
        reg_argv[rk] = NULL;
        int grc = cleft_run_git(repo_cwd, reg_argv, NULL, NULL, NULL, 0);
        if (grc != 0) {
            rc = CLEFT_ERR_GENERIC;
            fail_exit_code = grc;
            goto cleanup_fail;
        }
        dest_created = true;
        if (create_new_branch && !overwrite_branch) {
            branch_created = true;
        }
        cleft_repo new_repo;
        if (cleft_repo_discover(dest_abs, &new_repo) != CLEFT_OK) {
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
        }
        snprintf(admin_dir, sizeof(admin_dir), "%s", new_repo.git_dir);
        admin_created = true;
        if ((src_extra.has_gitdir_include || cfg_extra.has_gitdir_include) && planned_admin[0] != '\0' && strcmp(admin_dir, planned_admin) != 0) {
            cleanup_del_reason = "admin_dir_changed";
            rc = CLEFT_ERR_FALLBACK;
            goto cleanup_fail;
        }
        if (!detach && !create_new_branch && target_full_ref[0] != '\0') {
            cleft_oid cur_branch_oid;
            if (cleft_refs_resolve_ref(repo.git_dir, repo.common_dir, cfg.hash_alg, target_full_ref, &cur_branch_oid) != CLEFT_OK ||
                !cleft_oid_eq(&cur_branch_oid, &target_commit)) {
                cleanup_del_reason = "branch_moved_concurrently";
                rc = CLEFT_ERR_FALLBACK;
                goto cleanup_fail;
            }
        }
    } else {
        if (acquire_wt_lock(repo.common_dir, wt_lock_path, sizeof(wt_lock_path)) != CLEFT_OK) {
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
        }
        wt_lock_held = true;

        bool locked_now = false;
        if (check_existing_registered_worktree(repo.common_dir, dest_abs, &locked_now) != CLEFT_OK) {
            fprintf(stderr, "fatal: '%s' is already registered as a worktree\n", opts->dest_path);
            fail_exit_code = 128;
            rc = CLEFT_ERR_EXISTS;
            goto cleanup_fail;
        }

        if (!detach && target_full_ref[0] != '\0') {
            if (create_new_branch && !overwrite_branch && cleft_refs_branch_exists(repo.common_dir, target_full_ref)) {
                fprintf(stderr, "fatal: a branch named '%s' already exists\n", target_short_branch);
                fail_exit_code = 128;
                rc = CLEFT_ERR_EXISTS;
                goto cleanup_fail;
            }
            if (overwrite_branch || opts->force == 0) {
                char holder[CLEFT_PATH_MAX];
                if (check_branch_in_use(&repo, &cfg, target_full_ref, holder, sizeof(holder)) != CLEFT_OK) {
                    if (overwrite_branch) {
                        fprintf(stderr, "fatal: cannot force update the branch '%s' used by worktree at '%s'\n", target_short_branch, holder);
                    } else {
                        fprintf(stderr, "fatal: '%s' is already used by worktree at '%s'\n", target_short_branch, holder);
                    }
                    fail_exit_code = 128;
                    rc = CLEFT_ERR_EXISTS;
                    goto cleanup_fail;
                }
            }
        }

        const char *bname = path_basename_ptr(dest_abs);
        if (create_unique_admin_dir(repo.common_dir, bname, admin_dir, sizeof(admin_dir)) != CLEFT_OK) {
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
        }
        admin_created = true;
        if ((src_extra.has_gitdir_include || cfg_extra.has_gitdir_include) && planned_admin[0] != '\0' && strcmp(admin_dir, planned_admin) != 0) {
            cleanup_del_reason = "admin_dir_changed";
            rc = CLEFT_ERR_FALLBACK;
            goto cleanup_fail;
        }

        char lock_file[CLEFT_PATH_MAX];
        if (cleft_path_join(lock_file, sizeof(lock_file), admin_dir, "locked") != CLEFT_OK ||
            cleft_write_file_atomic(lock_file, "initializing\n", 13, 0666) != CLEFT_OK) {
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
        }

        if (mkdir(dest_abs, 0777) != 0) {
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
        }
        dest_created = true;

        char dotgit_path[CLEFT_PATH_MAX];
        if (cleft_path_join(dotgit_path, sizeof(dotgit_path), dest_abs, ".git") != CLEFT_OK) {
            rc = CLEFT_ERR_FORMAT;
            goto cleanup_fail;
        }
        char gitdir_content[CLEFT_PATH_MAX + 16];
        char dotgit_content[CLEFT_PATH_MAX + 16];
        char commondir_content[CLEFT_PATH_MAX + 16];

        snprintf(gitdir_content, sizeof(gitdir_content), "%s\n", dotgit_path);
        snprintf(dotgit_content, sizeof(dotgit_content), "gitdir: %s\n", admin_dir);
        snprintf(commondir_content, sizeof(commondir_content), "../..\n");

        char admin_gitdir[CLEFT_PATH_MAX];
        char admin_commondir[CLEFT_PATH_MAX];
        char admin_head[CLEFT_PATH_MAX];
        if (cleft_path_join(admin_gitdir, sizeof(admin_gitdir), admin_dir, "gitdir") != CLEFT_OK ||
            cleft_path_join(admin_commondir, sizeof(admin_commondir), admin_dir, "commondir") != CLEFT_OK ||
            cleft_path_join(admin_head, sizeof(admin_head), admin_dir, "HEAD") != CLEFT_OK) {
            rc = CLEFT_ERR_FORMAT;
            goto cleanup_fail;
        }
        if (cleft_write_file_atomic(admin_gitdir, gitdir_content, strlen(gitdir_content), 0666) != CLEFT_OK ||
            cleft_write_file_atomic(admin_commondir, commondir_content, strlen(commondir_content), 0666) != CLEFT_OK ||
            cleft_write_file_atomic(dotgit_path, dotgit_content, strlen(dotgit_content), 0666) != CLEFT_OK) {
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
        }

        if (create_new_branch) {
            cleft_oid old_branch_oid;
            bool had_old_branch = overwrite_branch &&
                cleft_refs_resolve_ref(repo.git_dir, repo.common_dir, cfg.hash_alg, target_full_ref, &old_branch_oid) == CLEFT_OK;
            if (cleft_refs_write_branch(repo.common_dir, target_full_ref, &target_commit, overwrite_branch) != CLEFT_OK) {
                fprintf(stderr, "fatal: a branch named '%s' already exists\n", target_short_branch);
                fail_exit_code = 128;
                rc = CLEFT_ERR_EXISTS;
                goto cleanup_fail;
            }
            branch_created = !had_old_branch;
            char branch_log[CLEFT_PATH_MAX];
            if (cleft_path_join(branch_log, sizeof(branch_log), repo.common_dir, "logs") == CLEFT_OK) {
                char full_log[CLEFT_PATH_MAX];
                if (cleft_path_join(full_log, sizeof(full_log), branch_log, target_full_ref) == CLEFT_OK) {
                    struct stat log_st;
                    bool log_exists = stat(full_log, &log_st) == 0;
                    bool want_log = cfg_extra.log_all_ref_updates_explicit
                        ? cfg_extra.log_all_ref_updates
                        : (!cfg.is_bare || log_exists);
                    if (want_log) {
                        char rmsg[512];
                        const char *from_desc = opts->commit_ish != NULL ? opts->commit_ish : "HEAD";
                        snprintf(rmsg, sizeof(rmsg), had_old_branch ? "branch: Reset to %s" : "branch: Created from %s", from_desc);
                        (void)append_reflog_entry(full_log, cfg.hash_alg, had_old_branch ? &old_branch_oid : NULL, &target_commit, rmsg, false);
                    }
                }
            }
        }

        char head_content[CLEFT_PATH_MAX + 16];
        if (detach) {
            char hex[CLEFT_OID_MAX_HEXSZ + 1];
            cleft_oid_to_hex(&target_commit, hex);
            snprintf(head_content, sizeof(head_content), "%s\n", hex);
        } else {
            snprintf(head_content, sizeof(head_content), "ref: %s\n", target_full_ref);
        }
        if (cleft_write_file_atomic(admin_head, head_content, strlen(head_content), 0666) != CLEFT_OK) {
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
        }

        if (!detach && !create_new_branch && target_full_ref[0] != '\0') {
            cleft_oid cur_branch_oid;
            if (cleft_refs_resolve_ref(repo.git_dir, repo.common_dir, cfg.hash_alg, target_full_ref, &cur_branch_oid) != CLEFT_OK ||
                !cleft_oid_eq(&cur_branch_oid, &target_commit)) {
                cleanup_del_reason = "branch_moved_concurrently";
                rc = CLEFT_ERR_FALLBACK;
                goto cleanup_fail;
            }
        }

        (void)unlink(wt_lock_path);
        wt_lock_held = false;

        (void)write_reflog_head(admin_dir, cfg.hash_alg, &target_commit, detach ? "HEAD" : target_short_branch);

        if (cfg.worktree_config) {
            char src_wt_cfg[CLEFT_PATH_MAX];
            char dst_wt_cfg[CLEFT_PATH_MAX];
            if (cleft_path_join(src_wt_cfg, sizeof(src_wt_cfg), repo.git_dir, "config.worktree") == CLEFT_OK &&
                cleft_path_join(dst_wt_cfg, sizeof(dst_wt_cfg), admin_dir, "config.worktree") == CLEFT_OK) {
                copy_worktree_config_filtered(src_wt_cfg, dst_wt_cfg);
            }
        }
        if (cfg.sparse_checkout) {
            char src_sc[CLEFT_PATH_MAX];
            char dst_info[CLEFT_PATH_MAX];
            char dst_sc[CLEFT_PATH_MAX];
            uint8_t *sc_raw = NULL;
            size_t sc_len = 0;
            if ((cleft_path_join(src_sc, sizeof(src_sc), repo.git_dir, "info/sparse-checkout") == CLEFT_OK &&
                 cleft_read_entire_file(src_sc, &sc_raw, &sc_len) == CLEFT_OK) ||
                (cleft_path_join(src_sc, sizeof(src_sc), repo.common_dir, "info/sparse-checkout") == CLEFT_OK &&
                 cleft_read_entire_file(src_sc, &sc_raw, &sc_len) == CLEFT_OK)) {
                if (cleft_path_join(dst_info, sizeof(dst_info), admin_dir, "info") == CLEFT_OK &&
                    cleft_mkdir_p(dst_info, 0777) == CLEFT_OK &&
                    cleft_path_join(dst_sc, sizeof(dst_sc), dst_info, "sparse-checkout") == CLEFT_OK) {
                    (void)cleft_write_file_atomic(dst_sc, sc_raw, sc_len, 0666);
                }
                free(sc_raw);
            }
        }
    }

    {
        char admin_orig_head[CLEFT_PATH_MAX];
        if (cleft_path_join(admin_orig_head, sizeof(admin_orig_head), admin_dir, "ORIG_HEAD") == CLEFT_OK) {
            char oh[CLEFT_OID_MAX_HEXSZ + 2];
            cleft_oid_to_hex(&target_commit, oh);
            size_t ohl = strlen(oh);
            oh[ohl++] = '\n';
            (void)cleft_write_file_atomic(admin_orig_head, oh, ohl, 0666);
        }
    }

    if (create_new_branch && !(opts->track_explicit && !opts->track_value)) {
        const char *up_ref = resolved_branch_ref;
        if (up_ref[0] == '\0' &&
            (opts->commit_ish == NULL || strcmp(opts->commit_ish, "HEAD") == 0 || strcmp(opts->commit_ish, "@") == 0) &&
            strncmp(source_head_full_ref, "refs/heads/", 11) == 0) {
            up_ref = source_head_full_ref;
        }
        bool is_remote = strncmp(up_ref, "refs/remotes/", 13) == 0;
        bool is_local = strncmp(up_ref, "refs/heads/", 11) == 0;
        bool set_up = false;
        if (src_extra.auto_setup_merge == CLEFT_ASM_TRUE) {
            set_up = is_remote;
        } else if (src_extra.auto_setup_merge == CLEFT_ASM_ALWAYS) {
            set_up = is_remote || is_local;
        } else if (src_extra.auto_setup_merge == CLEFT_ASM_SIMPLE && is_remote) {
            const char *slash = strchr(up_ref + 13, '/');
            set_up = slash != NULL && strcmp(slash + 1, target_short_branch) == 0;
        }
        if (set_up) {
            char up_arg[CLEFT_PATH_MAX + 24];
            snprintf(up_arg, sizeof(up_arg), "--set-upstream-to=%s", up_ref);
            const char *up_argv[] = {"branch", "-q", up_arg, target_short_branch, NULL};
            (void)cleft_run_git(repo_cwd, up_argv, NULL, NULL, NULL, 0);
        }
    }

    double t_after_reg = cleft_now_ms();
    stats.ms_register = t_after_reg - t_after_plan;

    rc = cleft_cow_materialize(
        &cfg,
        opts,
        &odb,
        donors,
        donor_count,
        dest_abs,
        &plan,
        &stats,
        &g_cleft_cancel
    );
    if (rc != CLEFT_OK || g_cleft_cancel != 0) {
        goto cleanup_fail;
    }

    double t_after_mat = cleft_now_ms();
    stats.ms_materialize = t_after_mat - t_after_reg;

    int index_ver = opts->index_version_override != 0
        ? opts->index_version_override
        : (cfg.index_version_explicit ? cfg.index_version : 4);

    char admin_index[CLEFT_PATH_MAX];
    if (cleft_path_join(admin_index, sizeof(admin_index), admin_dir, "index") != CLEFT_OK) {
        rc = CLEFT_ERR_FORMAT;
        goto cleanup_fail;
    }

    if (write_plan_index(admin_index, index_ver, cfg.hash_alg, &plan) != CLEFT_OK) {
        rc = CLEFT_ERR_IO;
        goto cleanup_fail;
    }

    if (plan.attr_checkout_count > 0) {
        if (run_attr_checkout_hybrid(admin_dir, dest_abs, &plan) != CLEFT_OK) {
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
        }
        if (write_plan_index(admin_index, index_ver, cfg.hash_alg, &plan) != CLEFT_OK) {
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
        }
    }

    if (!detach && !create_new_branch && target_full_ref[0] != '\0') {
        cleft_oid cur_branch_oid;
        if (cleft_refs_resolve_ref(repo.git_dir, repo.common_dir, cfg.hash_alg, target_full_ref, &cur_branch_oid) != CLEFT_OK ||
            !cleft_oid_eq(&cur_branch_oid, &target_commit)) {
            cleanup_del_reason = "branch_moved_concurrently";
            rc = CLEFT_ERR_FALLBACK;
            goto cleanup_fail;
        }
    }

    double t_after_idx = cleft_now_ms();
    stats.ms_index = t_after_idx - t_after_mat;

    if (!delegate_reg) {
        char lock_file[CLEFT_PATH_MAX];
        if (cleft_path_join(lock_file, sizeof(lock_file), admin_dir, "locked") == CLEFT_OK) {
            if (opts->lock) {
                const char *reason = opts->lock_reason != NULL ? opts->lock_reason : "";
                size_t rlen = strlen(reason);
                if (rlen == 0) {
                    (void)cleft_write_file_atomic(lock_file, "", 0, 0666);
                } else {
                    char *lbuf = malloc(rlen + 2);
                    if (lbuf != NULL) {
                        memcpy(lbuf, reason, rlen);
                        lbuf[rlen] = '\n';
                        (void)cleft_write_file_atomic(lock_file, lbuf, rlen + 1, 0666);
                        free(lbuf);
                    }
                }
            } else {
                (void)unlink(lock_file);
            }
        }
    }

    bool do_include = opts->include_explicit ? opts->include_ignored : cfg.auto_include;
    if (do_include && !repo.is_bare && repo.top_level[0] != '\0') {
        (void)apply_include_file(repo.top_level, repo.git_dir, dest_abs, admin_dir, cfg.hash_alg, &stats.included_entries);
    }

    int hook_rc = 0;
    char post_checkout_hook[CLEFT_PATH_MAX];
    if (hook_exists_exec(&src_cfg, repo.common_dir, repo_cwd, "post-checkout", post_checkout_hook, sizeof(post_checkout_hook))) {
        hook_rc = run_post_checkout_hook(post_checkout_hook, dest_abs, cfg.hash_alg, &target_commit, opts->json_output);
    }

    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGTERM, &old_term, NULL);
    sigaction(SIGHUP, &old_hup, NULL);

    stats.ms_total = cleft_now_ms() - t_start;

    if (opts->json_output) {
        if (hook_rc != 0) {
            emit_json_error("cleft", hook_rc, NULL, "post-checkout hook failed");
        } else {
            emit_json_result(dest_abs, &target_commit, target_short_branch, detach, &stats, "cleft");
        }
    } else if (!opts->quiet) {
        char hex[CLEFT_OID_MAX_HEXSZ + 1];
        cleft_oid_to_hex(&target_commit, hex);
        char short7[8];
        memcpy(short7, hex, 7);
        short7[7] = '\0';
        char subj[256];
        extract_commit_subject(&odb, &target_commit, subj, sizeof(subj));
        if (detach) {
            fprintf(stderr, "Preparing worktree (detached HEAD %s)\n", short7);
        } else if (create_new_branch) {
            fprintf(stderr, "Preparing worktree (new branch '%s')\n", target_short_branch);
        } else {
            fprintf(stderr, "Preparing worktree (checking out '%s')\n", target_short_branch);
        }
        fprintf(stderr, "HEAD is now at %s %s\n", short7, subj);
    }

    cleft_plan_free(&plan);
    free_donors(donors, donor_count);
    cleft_odb_close(&odb);
    return hook_rc;

cleanup_fail:
    if (wt_lock_held) {
        (void)unlink(wt_lock_path);
        wt_lock_held = false;
    }
    if (dest_created) {
        (void)cleft_rm_rf(dest_abs);
    }
    if (admin_created && admin_dir[0] != '\0') {
        (void)cleft_rm_rf(admin_dir);
    }
    if (branch_created && target_full_ref[0] != '\0') {
        (void)cleft_refs_delete_branch(repo.common_dir, target_full_ref);
        char blog[CLEFT_PATH_MAX];
        if (cleft_path_join(blog, sizeof(blog), repo.common_dir, "logs") == CLEFT_OK) {
            char full_blog[CLEFT_PATH_MAX];
            if (cleft_path_join(full_blog, sizeof(full_blog), blog, target_full_ref) == CLEFT_OK) {
                (void)unlink(full_blog);
            }
        }
    }
    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGTERM, &old_term, NULL);
    sigaction(SIGHUP, &old_hup, NULL);

    int sig_caught = (int)g_cleft_cancel;
    cleft_plan_free(&plan);
    free_donors(donors, donor_count);
    cleft_odb_close(&odb);

    if (sig_caught != 0) {
        raise(sig_caught);
        return 128 + sig_caught;
    }
    if (fail_exit_code != 0) {
        return fail_exit_code;
    }
    if (rc == CLEFT_ERR_NOTFOUND || rc == CLEFT_ERR_FORMAT) {
        fprintf(stderr, "fatal: failed to materialize worktree\n");
        return 128;
    }
    return delegate_git_worktree_add(opts, cleanup_del_reason, t_start);

odb_delegate:
    free_donors(donors, donor_count);
    cleft_odb_close(&odb);
    return delegate_git_worktree_add(opts, odb_del_reason, t_start);

odb_fail_128:
    free_donors(donors, donor_count);
    cleft_odb_close(&odb);
    return 128;
}

CLEFT_WT_COLD int cleft_cmd_include(const char *dest_wt_path, bool json_output) {
    cleft_repo repo;
    if (cleft_repo_discover(NULL, &repo) != CLEFT_OK || repo.is_bare) {
        fprintf(stderr, "fatal: not in a git worktree\n");
        return 128;
    }
    cleft_config cfg;
    (void)cleft_config_load(repo.git_dir, repo.common_dir, repo.top_level, &cfg);
    char dest_abs[CLEFT_PATH_MAX];
    if (cleft_path_realpath(dest_wt_path, dest_abs, sizeof(dest_abs)) != CLEFT_OK) {
        fprintf(stderr, "fatal: destination path '%s' does not exist\n", dest_wt_path);
        return 128;
    }
    cleft_repo dest_repo;
    const char *dest_git_dir = NULL;
    if (cleft_repo_discover(dest_abs, &dest_repo) == CLEFT_OK && !dest_repo.is_bare) {
        dest_git_dir = dest_repo.git_dir;
    }
    uint64_t count = 0;
    (void)apply_include_file(repo.top_level, repo.git_dir, dest_abs, dest_git_dir, cfg.hash_alg, &count);
    if (json_output) {
        cleft_buf j;
        cleft_buf_init(&j);
        (void)cleft_buf_append_str(&j, "{\"ok\":true,\"path\":");
        cleft_json_append_escaped(&j, dest_abs);
        (void)cleft_buf_appendf(&j, ",\"included_entries\":%llu}\n", (unsigned long long)count);
        (void)fwrite(j.data, 1, j.len, stdout);
        cleft_buf_free(&j);
    } else {
        printf("Cloned %llu ignored cache entries into %s\n", (unsigned long long)count, dest_abs);
    }
    return 0;
}

CLEFT_WT_COLD int cleft_cmd_doctor(bool json_output) {
    cleft_bump_nofile();
    char cwd[CLEFT_PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        return 1;
    }
    cleft_repo repo;
    bool in_repo = cleft_repo_discover(cwd, &repo) == CLEFT_OK;
    cleft_config cfg;
    cleft_config_init(&cfg);
    if (in_repo) {
        (void)cleft_config_load(repo.git_dir, repo.common_dir, repo.is_bare ? repo.git_dir : repo.top_level, &cfg);
    }
    const char *probe_dir = (in_repo && !repo.is_bare) ? repo.top_level : cwd;
    cleft_cow_probe_result probe;
    (void)cleft_cow_probe(probe_dir, probe_dir, &probe);

    if (json_output) {
        cleft_buf j;
        cleft_buf_init(&j);
        (void)cleft_buf_appendf(
            &j,
            "{\"version\":\"%s\",\"cow_supported\":%s,\"filesystem\":",
            CLEFT_VERSION,
            probe.supported ? "true" : "false"
        );
        cleft_json_append_escaped(&j, probe.fs_type);
        (void)cleft_buf_appendf(
            &j,
            ",\"extent_shared_verified\":%s,\"case_sensitive\":%s,\"rlimit_nofile\":%ld,"
            "\"in_git_repo\":%s,\"index_version_default\":%d,\"object_format\":\"%s\",\"detail\":",
            probe.extent_shared_verified ? "true" : "false",
            probe.case_sensitive ? "true" : "false",
            probe.rlimit_nofile,
            in_repo ? "true" : "false",
            cfg.index_version_explicit ? cfg.index_version : 4,
            cfg.hash_alg == CLEFT_HASH_SHA256 ? "sha256" : "sha1"
        );
        cleft_json_append_escaped(&j, probe.detail);
        (void)cleft_buf_append_str(&j, "}\n");
        (void)fwrite(j.data, 1, j.len, stdout);
        cleft_buf_free(&j);
    } else {
        printf("cleft %s\n", CLEFT_VERSION);
        printf("filesystem:       %s\n", probe.fs_type);
        printf("cow_supported:    %s (%s)\n", probe.supported ? "yes" : "no", probe.detail);
        printf("extent_verified:  %s\n", probe.extent_shared_verified ? "yes" : "no");
        printf("case_sensitive:   %s\n", probe.case_sensitive ? "yes" : "no");
        printf("rlimit_nofile:    %ld\n", probe.rlimit_nofile);
        printf("index_version:    %d%s\n",
               cfg.index_version_explicit ? cfg.index_version : 4,
               cfg.index_version_explicit ? " (configured)" : " (default v4)");
        if (in_repo) {
            printf("object_format:    %s\n", cfg.hash_alg == CLEFT_HASH_SHA256 ? "sha256" : "sha1");
        }
    }
    return 0;
}
