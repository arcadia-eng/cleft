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
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__clang__)
#define CLEFT_WT_COLD __attribute__((cold, minsize))
#define CLEFT_WT_NOINLINE __attribute__((cold, minsize, noinline))
#else
#define CLEFT_WT_COLD __attribute__((cold))
#define CLEFT_WT_NOINLINE __attribute__((cold, noinline))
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

static CLEFT_WT_NOINLINE __attribute__((format(printf, 1, 2))) int fatal_err(const char *fmt, ...) {
    char msg[CLEFT_PATH_MAX + 256];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    fprintf(stderr, "fatal: %s\n", msg);
    return 128;
}

static CLEFT_WT_COLD void flush_json_buf(cleft_buf *j) {
    (void)fwrite(j->data, 1, j->len, stdout);
    cleft_buf_free(j);
}

static CLEFT_WT_NOINLINE void append_json_kv_str(cleft_buf *j, const char *prefix, const char *val) {
    (void)cleft_buf_append_str(j, prefix);
    if (val == NULL) {
        (void)cleft_buf_append_str(j, "null");
    } else {
        cleft_json_append_escaped(j, val);
    }
}

static CLEFT_WT_NOINLINE int write_joined_file(const char *dir, const char *name, const void *data, size_t len) {
    char p[CLEFT_PATH_MAX];
    if (cleft_path_join(p, sizeof(p), dir, name) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    return cleft_write_file_atomic(p, data, len, 0666);
}

static CLEFT_WT_NOINLINE __attribute__((format(printf, 3, 4))) int write_joined_fmt(
    const char *dir,
    const char *name,
    const char *fmt,
    ...
) {
    char buf[CLEFT_PATH_MAX + 32];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(buf)) {
        return CLEFT_ERR_FORMAT;
    }
    return write_joined_file(dir, name, buf, (size_t)n);
}

static CLEFT_WT_COLD bool join_path_resolve_rel(const char *base_dir, const char *rel, char *out, size_t out_sz) {
    if (rel[0] == '/') {
        cleft_copy_cstr(out, out_sz, rel);
        return true;
    }
    return cleft_path_join(out, out_sz, base_dir, rel) == CLEFT_OK;
}

static CLEFT_WT_NOINLINE bool joined_lstat_exists(const char *dir, const char *name) {
    char p[CLEFT_PATH_MAX];
    struct stat st;
    return cleft_path_join(p, sizeof(p), dir, name) == CLEFT_OK && lstat(p, &st) == 0;
}

static CLEFT_WT_COLD bool is_git_dir(const char *dir) {
    char head[CLEFT_PATH_MAX];
    struct stat st;
    if (cleft_path_join(head, sizeof(head), dir, "HEAD") != CLEFT_OK) {
        return false;
    }
    return stat(head, &st) == 0 && S_ISREG(st.st_mode);
}

static CLEFT_WT_COLD int resolve_common_dir(const char *git_dir, char *common_out, size_t common_sz) {
    char cd_file[CLEFT_PATH_MAX];
    if (cleft_path_join(cd_file, sizeof(cd_file), git_dir, "commondir") != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    char rel[CLEFT_PATH_MAX];
    if (!cleft_read_trimmed_file(cd_file, rel, sizeof(rel))) {
        return cleft_path_realpath(git_dir, common_out, common_sz);
    }
    char joined[CLEFT_PATH_MAX];
    if (!join_path_resolve_rel(git_dir, rel, joined, sizeof(joined))) {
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
        char resolved_gd[CLEFT_PATH_MAX];
        const char *found_gd = NULL;
        if (cleft_path_join(dotgit, sizeof(dotgit), cur, ".git") == CLEFT_OK) {
            struct stat st;
            if (stat(dotgit, &st) == 0) {
                if (S_ISDIR(st.st_mode) && is_git_dir(dotgit)) {
                    found_gd = dotgit;
                } else if (S_ISREG(st.st_mode)) {
                    char line[CLEFT_PATH_MAX];
                    if (cleft_read_trimmed_file(dotgit, line, sizeof(line)) && strncmp(line, "gitdir:", 7) == 0) {
                        const char *gd = line + 7;
                        while (*gd == ' ' || *gd == '\t') {
                            gd++;
                        }
                        if (!join_path_resolve_rel(cur, gd, resolved_gd, sizeof(resolved_gd))) {
                            return CLEFT_ERR_FORMAT;
                        }
                        found_gd = resolved_gd;
                    }
                }
                if (found_gd != NULL) {
                    cleft_copy_cstr(repo->top_level, sizeof(repo->top_level), cur);
                }
            }
        }
        if (found_gd == NULL && is_git_dir(cur)) {
            repo->is_bare = true;
            found_gd = cur;
        }
        if (found_gd != NULL) {
            if (cleft_path_realpath(found_gd, repo->git_dir, sizeof(repo->git_dir)) != CLEFT_OK) {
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
        cleft_copy_cstr(cur, sizeof(cur), parent);
    }
    return CLEFT_ERR_NOTFOUND;
}

static CLEFT_WT_NOINLINE bool hook_exists_exec(const cleft_config *cfg, const char *common_dir, const char *top_level, const char *hook_name, char *path_out, size_t path_sz) {
    char hdir[CLEFT_PATH_MAX];
    if (cfg->hooks_path[0] != '\0') {
        if (cfg->hooks_path[0] != '/' && (top_level == NULL || top_level[0] == '\0')) {
            return false;
        }
        if (!join_path_resolve_rel(top_level, cfg->hooks_path, hdir, sizeof(hdir))) {
            return false;
        }
    } else if (cleft_path_join(hdir, sizeof(hdir), common_dir, "hooks") != CLEFT_OK) {
        return false;
    }
    char hpath[CLEFT_PATH_MAX];
    if (cleft_path_join(hpath, sizeof(hpath), hdir, hook_name) != CLEFT_OK) {
        return false;
    }
    if (access(hpath, X_OK) == 0) {
        if (path_out != NULL) {
            cleft_copy_cstr(path_out, path_sz, hpath);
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
        char *sh_argv[6];
        sh_argv[0] = (char *)"sh";
        sh_argv[1] = (char *)hook_path;
        sh_argv[2] = zero_hex;
        sh_argv[3] = new_hex;
        sh_argv[4] = (char *)"1";
        sh_argv[5] = NULL;
        execv(hook_path, sh_argv + 1);
        if (errno == ENOEXEC) {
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

static CLEFT_WT_COLD void free_inc_rules(inc_rule *rules, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(rules[i].pattern);
    }
    free(rules);
}

static CLEFT_WT_COLD void free_inc_cands(inc_candidate *cands, size_t count) {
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
    const uint8_t *lp = NULL;
    size_t l = 0;
    while (cleft_next_line(raw, len, &i, &lp, &l)) {
        size_t start = (size_t)(lp - raw);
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
        char *p = line;
        bool negated = false;
        if (p[0] == '!') {
            negated = true;
            p++;
        } else if (p[0] == '\\' && (p[1] == '#' || p[1] == '!')) {
            p++;
        }
        size_t cl = 0;
        for (size_t k = 0; p[k] != '\0'; k++) {
            if (p[k] == '\\' && (p[k + 1] == ' ' || p[k + 1] == '\t')) {
                k++;
            }
            p[cl++] = p[k];
        }
        p[cl] = '\0';
        bool dir_only = false;
        while (cl > 0 && p[cl - 1] == '/') {
            dir_only = true;
            p[--cl] = '\0';
        }
        const char *pat_start = p;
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
        if (!cleft_vec_grow((void **)&rules, &cap, count + 1, sizeof(inc_rule), 16)) {
            free_inc_rules(rules, count);
            return CLEFT_ERR_NOMEM;
        }
        char *dup = strdup(pat_start);
        if (dup == NULL) {
            free_inc_rules(rules, count);
            return CLEFT_ERR_NOMEM;
        }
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

static CLEFT_WT_COLD void eval_inc_rules(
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
    if (!cleft_vec_grow((void **)&ctx->cands, &ctx->cand_cap, ctx->cand_count + 1, sizeof(inc_candidate), 64)) {
        return CLEFT_ERR_NOMEM;
    }
    char *dup = strdup(rel);
    if (dup == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    ctx->cands[ctx->cand_count].rel = dup;
    ctx->cands[ctx->cand_count].mode = mode;
    ctx->cands[ctx->cand_count].is_symlink = is_symlink;
    ctx->cand_count++;
    return CLEFT_OK;
}

static CLEFT_WT_NOINLINE bool fstatat_is(int fd, const char *name, mode_t type) {
    struct stat st;
    return fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && (type == 0 || (st.st_mode & S_IFMT) == type);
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
        if (fstatat_is(dir_fd, ".git", 0) ||
            (fstatat_is(dir_fd, "HEAD", S_IFREG) && fstatat_is(dir_fd, "objects", S_IFDIR) &&
             (fstatat_is(dir_fd, "refs", S_IFDIR) || fstatat_is(dir_fd, "reftable", S_IFDIR)))) {
            return CLEFT_OK;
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
            if (strlen(ent->d_name) >= sizeof(rel)) {
                continue;
            }
            cleft_copy_cstr(rel, sizeof(rel), ent->d_name);
        } else if (cleft_path_join(rel, sizeof(rel), rel_prefix, ent->d_name) != CLEFT_OK) {
            continue;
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
        if (strlen(ctx->dst_wt) + 1 + rel_len >= CLEFT_PATH_MAX || joined_lstat_exists(ctx->dst_wt, rel)) {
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

static CLEFT_WT_NOINLINE bool read_safe_include_file(const char *src_wt_real, const char *name, uint8_t **raw_out, size_t *len_out) {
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

static CLEFT_WT_NOINLINE int apply_include_file(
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
    const char *idx_dirs[2] = {src_git_dir, dst_git_dir};
    cleft_index *idxs[2] = {&src_idx, &dst_idx};
    bool idx_loaded[2] = {false, false};
    for (int k = 0; k < 2; k++) {
        char p[CLEFT_PATH_MAX];
        if (idx_dirs[k] != NULL && idx_dirs[k][0] != '\0' &&
            cleft_path_join(p, sizeof(p), idx_dirs[k], "index") == CLEFT_OK &&
            cleft_index_read(p, alg, idxs[k]) == CLEFT_OK) {
            idx_loaded[k] = true;
        }
    }
    inc_walk_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.src_wt = src_wt;
    ctx.src_wt_real = src_wt_real;
    ctx.dst_wt = dst_wt;
    ctx.src_idx = idx_loaded[0] ? &src_idx : NULL;
    ctx.dst_idx = idx_loaded[1] ? &dst_idx : NULL;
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
                    if (!cleft_vec_grow((void **)&ign, &ign_cap, ign_count + 1, sizeof(const char *), 64)) {
                        break;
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
    for (int k = 0; k < 2; k++) {
        if (idx_loaded[k]) {
            cleft_index_free(idxs[k]);
        }
    }
    free_inc_rules(rules, rule_count);
    return CLEFT_OK;
}

#define MAX_DONORS 16

static CLEFT_WT_NOINLINE bool resolve_admin_wt_root(
    const char *admin,
    bool resolve_rel_real,
    bool require_dotgit,
    char *wt_root,
    size_t wt_sz
) {
    char gd[CLEFT_PATH_MAX];
    if (!cleft_read_joined_trimmed_file(admin, "gitdir", gd, sizeof(gd))) {
        return false;
    }
    char full_gd[CLEFT_PATH_MAX];
    if (!join_path_resolve_rel(admin, gd, full_gd, sizeof(full_gd))) {
        return false;
    }
    if (gd[0] != '/' && resolve_rel_real) {
        char real_gd[CLEFT_PATH_MAX];
        if (cleft_path_realpath(full_gd, real_gd, sizeof(real_gd)) != CLEFT_OK) {
            return false;
        }
        cleft_copy_cstr(full_gd, sizeof(full_gd), real_gd);
    }
    if (require_dotgit) {
        struct stat dg_st;
        if (lstat(full_gd, &dg_st) != 0) {
            return false;
        }
    }
    return cleft_path_dirname(full_gd, wt_root, wt_sz) == CLEFT_OK;
}

static CLEFT_WT_NOINLINE void set_donor_entry(cleft_donor_wt *d, const char *root, const char *idx, dev_t dev) {
    cleft_copy_cstr(d->root_dir, sizeof(d->root_dir), root);
    cleft_copy_cstr(d->index_path, sizeof(d->index_path), idx);
    d->dev = dev;
    d->loaded = true;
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
            cleft_copy_cstr(donors[0].root_dir, sizeof(donors[0].root_dir), repo->top_level);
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
            cleft_path_join(main_idx, sizeof(main_idx), repo->common_dir, "index") == CLEFT_OK &&
            cleft_index_read(main_idx, alg, &donors[count].index) == CLEFT_OK) {
            set_donor_entry(&donors[count++], main_wt, main_idx, st.st_dev);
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
        char idx_file[CLEFT_PATH_MAX];
        char lock_buf[32];
        if (cleft_path_join(admin, sizeof(admin), wts_dir, ent->d_name) != CLEFT_OK ||
            cleft_path_join(idx_file, sizeof(idx_file), admin, "index") != CLEFT_OK) {
            continue;
        }
        if (cleft_read_joined_trimmed_file(admin, "locked", lock_buf, sizeof(lock_buf)) &&
            strncmp(lock_buf, "initializing", 12) == 0) {
            continue;
        }
        if (joined_lstat_exists(admin, "MERGE_HEAD")) {
            continue;
        }
        char wt_root[CLEFT_PATH_MAX];
        if (!resolve_admin_wt_root(admin, true, true, wt_root, sizeof(wt_root))) {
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
            set_donor_entry(&donors[count++], wt_root, idx_file, st.st_dev);
        }
    }
    closedir(d);
    return count;
}

static CLEFT_WT_COLD void free_donors(cleft_donor_wt *donors, size_t count) {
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

static CLEFT_WT_COLD void sanitize_admin_base(const char *base_name, char *clean_base, size_t clean_sz) {
    size_t out_l = 0;
    char prev = '\0';
    for (size_t i = 0; base_name[i] != '\0' && out_l + 1 < clean_sz; i++) {
        unsigned char c = (unsigned char)base_name[i];
        if (c == '/' || (c == '.' && prev == '.')) {
            continue;
        }
        char out_c = (char)c;
        if (c <= 0x20u || c == 0x7fu || strchr("~^:?*[\\", (int)c) != NULL ||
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

static CLEFT_WT_COLD int find_or_create_admin_dir(
    const char *common_dir,
    const char *base_name,
    bool create,
    char *admin_dir_out,
    size_t admin_sz
) {
    char wts_root[CLEFT_PATH_MAX];
    if (cleft_path_join(wts_root, sizeof(wts_root), common_dir, "worktrees") != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    if (create && cleft_mkdir_p(wts_root, 0777) != CLEFT_OK) {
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
        bool avail = false;
        if (create) {
            if (mkdir(cand, 0777) == 0) {
                avail = true;
            } else if (errno != EEXIST) {
                return CLEFT_ERR_IO;
            }
        } else {
            struct stat st;
            avail = lstat(cand, &st) != 0;
        }
        if (avail) {
            if (strlen(cand) + 1 > admin_sz) {
                if (create) {
                    rmdir(cand);
                }
                return CLEFT_ERR_FORMAT;
            }
            cleft_copy_cstr(admin_dir_out, admin_sz, cand);
            return CLEFT_OK;
        }
    }
    return CLEFT_ERR_EXISTS;
}

static CLEFT_WT_COLD void extract_commit_subject(cleft_odb *odb, const cleft_oid *commit_oid, char *subj_out, size_t subj_sz) {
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

static CLEFT_WT_NOINLINE int append_reflog_entry(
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

static CLEFT_WT_COLD int write_reflog_head(const char *admin_dir, cleft_hash_alg alg, const cleft_oid *commit_oid) {
    char log_file[CLEFT_PATH_MAX];
    if (cleft_path_join(log_file, sizeof(log_file), admin_dir, "logs/HEAD") != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    return append_reflog_entry(log_file, alg, NULL, commit_oid, "reset: moving to HEAD", true);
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

static CLEFT_WT_NOINLINE void emit_json_result(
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
    append_json_kv_str(&j, "{\"ok\":true,\"backend\":", backend);
    append_json_kv_str(&j, ",\"path\":", dest_abs);
    append_json_kv_str(&j, ",\"commit\":", hex);
    append_json_kv_str(&j, ",\"branch\":", (detached || branch_name[0] == '\0') ? NULL : branch_name);
    (void)cleft_buf_appendf(
        &j,
        ",\"detached\":%s,\"cloned_files\":%llu,\"dir_cloned_subtrees\":%llu,"
        "\"oid_donor_matches\":%llu,\"dedup_cloned_files\":%llu,\"materialized_files\":%llu,"
        "\"symlink_files\":%llu,\"gitlink_entries\":%llu,\"attr_fallback_files\":%llu,"
        "\"zero_byte_files\":%llu,\"skipped_sparse_files\":%llu,\"included_entries\":%llu",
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
    append_json_kv_str(&j, ",\"fallback_reason\":", stats->fallback_reason[0] == '\0' ? NULL : stats->fallback_reason);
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
    flush_json_buf(&j);
}

static CLEFT_WT_COLD bool has_git_env_override(void) {
    for (size_t i = 0; i < 4; i++) {
        const char *v = getenv(k_git_env_vars[i]);
        if (v != NULL && v[0] != '\0') {
            return true;
        }
    }
    return false;
}

static CLEFT_WT_COLD int check_branch_in_use(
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
    char buf[CLEFT_PATH_MAX];
    if (!cleft_read_joined_trimmed_file(git_dir, "HEAD", buf, sizeof(buf)) || strncmp(buf, "ref:", 4) != 0) {
        return;
    }
    const char *target = buf + 4;
    while (*target == ' ' || *target == '\t') {
        target++;
    }
    if (full_out != NULL) {
        cleft_copy_cstr(full_out, full_sz, target);
    }
    if (short_out != NULL && strncmp(target, "refs/heads/", 11) == 0) {
        cleft_copy_cstr(short_out, short_sz, target + 11);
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
    return cleft_refs_is_ambiguous_name(git_dir, common_dir, alg, spec);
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
        const uint8_t *lp = NULL;
        size_t l = 0;
        while (cleft_next_line((const uint8_t *)out.data, out.len, &i, &lp, &l)) {
            const char *line = (const char *)lp;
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

static size_t skip_hws(const uint8_t *raw, size_t p, size_t end) {
    while (p < end && (raw[p] == ' ' || raw[p] == '\t')) {
        p++;
    }
    return p;
}

static bool line_ends_backslash(const uint8_t *line, size_t l) {
    while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) {
        l--;
    }
    return l > 0 && line[l - 1] == '\\';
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
            skip_cont = line_ends_backslash(raw + start, l);
            continue;
        }
        size_t end = start + l;
        size_t p = skip_hws(raw, start, end);
        if (p < end && raw[p] == '[') {
            size_t s0 = ++p;
            while (p < end && raw[p] != ']' && raw[p] != ' ' && raw[p] != '\t' && raw[p] != '\n' && raw[p] != '"') {
                p++;
            }
            size_t sl = p - s0;
            p = skip_hws(raw, p, end);
            in_core = !(p < end && raw[p] == '"') && cleft_str_eq_ci_n((const char *)(raw + s0), sl, "core");
        } else if (in_core && p < end && raw[p] != '#' && raw[p] != ';' && raw[p] != '\n' && raw[p] != '\r') {
            size_t k0 = p;
            while (p < end && strchr("= \t\n\r#;", (int)raw[p]) == NULL) {
                p++;
            }
            size_t kl = p - k0;
            bool strip_line = cleft_str_eq_ci_n((const char *)(raw + k0), kl, "worktree");
            if (!strip_line && cleft_str_eq_ci_n((const char *)(raw + k0), kl, "bare")) {
                p = skip_hws(raw, p, end);
                if (p < end && raw[p] == '=') {
                    p = skip_hws(raw, p + 1, end);
                    char vbuf[64];
                    size_t vl = 0;
                    bool in_q = false;
                    for (; p < end && raw[p] != '\n' && raw[p] != '\r'; p++) {
                        if (!in_q && (raw[p] == '#' || raw[p] == ';')) {
                            break;
                        }
                        if (raw[p] == '"') {
                            in_q = !in_q;
                        } else if (vl + 1 < sizeof(vbuf)) {
                            vbuf[vl++] = (char)raw[p];
                        }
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
                skip_cont = line_ends_backslash(raw + start, l);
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

static CLEFT_WT_NOINLINE void canonicalize_path_best(const char *path, char *out, size_t out_sz) {
    char cur[CLEFT_PATH_MAX];
    cleft_copy_cstr(cur, sizeof(cur), path);
    size_t clen = strlen(cur);
    while (clen > 1 && cur[clen - 1] == '/') {
        cur[--clen] = '\0';
    }
    char resolved[CLEFT_PATH_MAX];
    if (cleft_path_realpath(cur, resolved, sizeof(resolved)) == CLEFT_OK) {
        cleft_copy_cstr(out, out_sz, resolved);
        return;
    }
    char prefix[CLEFT_PATH_MAX];
    cleft_copy_cstr(prefix, sizeof(prefix), cur);
    for (;;) {
        char parent[CLEFT_PATH_MAX];
        if (cleft_path_dirname(prefix, parent, sizeof(parent)) != CLEFT_OK || strcmp(parent, prefix) == 0) {
            cleft_copy_cstr(out, out_sz, cur);
            return;
        }
        if (cleft_path_realpath(parent, resolved, sizeof(resolved)) == CLEFT_OK) {
            const char *rest = cur + strlen(parent);
            while (*rest == '/') {
                rest++;
            }
            if (*rest == '\0') {
                cleft_copy_cstr(out, out_sz, resolved);
            } else if (cleft_path_join(out, out_sz, resolved, rest) != CLEFT_OK) {
                cleft_copy_cstr(out, out_sz, cur);
            }
            return;
        }
        cleft_copy_cstr(prefix, sizeof(prefix), parent);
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
        char wt_root[CLEFT_PATH_MAX];
        if (cleft_path_join(admin, sizeof(admin), wts_dir, ent->d_name) != CLEFT_OK ||
            !resolve_admin_wt_root(admin, false, false, wt_root, sizeof(wt_root))) {
            continue;
        }
        char canon_wt[CLEFT_PATH_MAX];
        canonicalize_path_best(wt_root, canon_wt, sizeof(canon_wt));
        if (strcmp(canon_wt, canon_dest) == 0) {
            if (joined_lstat_exists(admin, "locked")) {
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
            char pbuf[32];
            if (cleft_read_trimmed_file(lock_path, pbuf, sizeof(pbuf))) {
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

static CLEFT_WT_NOINLINE int find_existing_ancestor_dir(const char *path, char *out, size_t out_sz, struct stat *st_out) {
    char cur[CLEFT_PATH_MAX];
    cleft_copy_cstr(cur, sizeof(cur), path);
    for (;;) {
        struct stat st;
        if (stat(cur, &st) == 0) {
            if (!S_ISDIR(st.st_mode)) {
                return CLEFT_ERR_IO;
            }
            if (strlen(cur) + 1 > out_sz) {
                return CLEFT_ERR_FORMAT;
            }
            cleft_copy_cstr(out, out_sz, cur);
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
        cleft_copy_cstr(cur, sizeof(cur), parent);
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
    (void)cleft_buf_appendf(&j, "{\"ok\":false,\"backend\":\"%s\",\"exit_code\":%d", backend, exit_code);
    append_json_kv_str(&j, ",\"fallback_reason\":", reason);
    append_json_kv_str(&j, ",\"error\":", err != NULL ? err : "");
    (void)cleft_buf_append_str(&j, "}\n");
    flush_json_buf(&j);
}

CLEFT_WT_NOINLINE int cleft_refuse_require_cow(bool json_out, const char *reason) {
    if (json_out) {
        char msg[320];
        snprintf(msg, sizeof(msg), "--require-cow: refusing fallback to git worktree add (%s)", reason);
        emit_json_error("cleft", 128, reason, msg);
        return 128;
    }
    return fatal_err("--require-cow: refusing fallback to git worktree add (%s)", reason);
}

static CLEFT_WT_NOINLINE int delegate_git_worktree_add(const cleft_add_opts *opts, const char *reason, double t_start) {
    if (opts->require_cow) {
        return cleft_refuse_require_cow(opts->json_output, reason);
    }
    const char **argv = malloc(((size_t)opts->orig_argc + 3) * sizeof(const char *));
    if (argv == NULL) {
        return 1;
    }
    size_t k = 0;
    argv[k++] = "git";
    argv[k++] = "worktree";
    static const char *const k_strip0[4] = {"--json", "--include", "--no-include", "--require-cow"};
    for (int i = 1; i < opts->orig_argc; i++) {
        const char *a = opts->orig_argv[i];
        bool skip = strncmp(a, "--verify=", 9) == 0 || strncmp(a, "--index-version=", 16) == 0;
        for (size_t s = 0; !skip && s < 4; s++) {
            skip = strcmp(a, k_strip0[s]) == 0;
        }
        if (skip) {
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
    cleft_buf_free(&err_b);
    cleft_stats st;
    memset(&st, 0, sizeof(st));
    st.ms_total = cleft_now_ms() - t_start;
    cleft_copy_cstr(st.fallback_reason, sizeof(st.fallback_reason), reason);
    char dest_abs[CLEFT_PATH_MAX];
    if (cleft_path_realpath(opts->dest_path, dest_abs, sizeof(dest_abs)) != CLEFT_OK) {
        cleft_copy_cstr(dest_abs, sizeof(dest_abs), opts->dest_path);
    }
    cleft_oid head_oid;
    memset(&head_oid, 0, sizeof(head_oid));
    head_oid.len = CLEFT_OID_SHA1_RAWSZ;
    char branch_name[CLEFT_PATH_MAX] = {0};
    out_b.len = 0;
    const char *rev_argv[] = {"rev-parse", "--verify", "-q", "HEAD", NULL};
    if (run_git_clean_env(dest_abs, rev_argv, &out_b) == 0 && out_b.len > 0) {
        cleft_trim_ws_end(out_b.data);
        size_t hlen = strlen(out_b.data);
        cleft_hash_alg alg = hlen == CLEFT_OID_MAX_HEXSZ ? CLEFT_HASH_SHA256 : CLEFT_HASH_SHA1;
        if (cleft_oid_from_hex(out_b.data, hlen, alg, &head_oid) != CLEFT_OK) {
            head_oid.len = (uint8_t)cleft_oid_rawsz(alg);
        }
    }
    out_b.len = 0;
    const char *sym_argv[] = {"symbolic-ref", "--short", "-q", "HEAD", NULL};
    bool is_detached = true;
    if (run_git_clean_env(dest_abs, sym_argv, &out_b) == 0 && out_b.len > 0) {
        cleft_trim_ws_end(out_b.data);
        cleft_copy_cstr(branch_name, sizeof(branch_name), out_b.data);
        is_detached = false;
    }
    cleft_buf_free(&out_b);
    emit_json_result(dest_abs, &head_oid, branch_name, is_detached, &st, "git");
    return 0;
}

static bool is_prev_branch_syntax(const char *s) {
    return s != NULL && (strcmp(s, "-") == 0 || strstr(s, "@{") != NULL);
}

static CLEFT_WT_COLD const char *preflight_delegate_reason(const cleft_add_opts *opts) {
    if (has_git_env_override()) {
        return "git_env_override";
    }
    const char *attr_src_env = getenv("GIT_ATTR_SOURCE");
    if (attr_src_env != NULL && attr_src_env[0] != '\0') {
        return "attr_source";
    }
    if (opts->no_checkout || opts->orphan || opts->track_explicit || opts->guess_remote_explicit) {
        return "flag_delegated";
    }
    if (is_prev_branch_syntax(opts->commit_ish)) {
        return "prev_branch_syntax";
    }
    if (is_prev_branch_syntax(opts->new_branch)) {
        return "prev_branch_target";
    }
    return NULL;
}

static CLEFT_WT_NOINLINE const char *config_delegate_reason(
    const cleft_config *cfg,
    const cleft_config_extra *extra,
    const char *common_dir,
    const char *repo_cwd,
    bool target_mode
) {
    static const struct {
        uint16_t off;
        uint8_t is_extra;
        const char *reason;
    } k_flags[8] = {
        {(uint16_t)offsetof(cleft_config, has_promisor), 0, "promisor_repo"},
        {(uint16_t)offsetof(cleft_config, has_config_hooks), 0, "config_hooks"},
        {(uint16_t)offsetof(cleft_config, has_reftable), 0, "reftable_repo"},
        {(uint16_t)offsetof(cleft_config_extra, shared_repository), 1, "shared_repository"},
        {(uint16_t)offsetof(cleft_config_extra, has_attr_tree), 1, "attr_tree"},
        {(uint16_t)offsetof(cleft_config_extra, ignore_stat), 1, "ignore_stat"},
        {(uint16_t)offsetof(cleft_config_extra, has_invalid_config), 1, "invalid_config"},
        {(uint16_t)offsetof(cleft_config_extra, has_worktree_rel_include), 1, "worktree_rel_include"}
    };
    const char *r = NULL;
    for (size_t i = 0; i < 8; i++) {
        const char *base = k_flags[i].is_extra ? (const char *)extra : (const char *)cfg;
        if (*(const bool *)(base + k_flags[i].off)) {
            r = k_flags[i].reason;
            break;
        }
    }
    if (r == NULL && cfg->has_include_if &&
        (target_mode || extra->has_onbranch_include || extra->has_gitdir_include)) {
        r = "include_if_onbranch";
    } else if (r == NULL &&
               (hook_exists_exec(cfg, common_dir, repo_cwd, "post-index-change", NULL, 0) ||
                hook_exists_exec(cfg, common_dir, repo_cwd, "reference-transaction", NULL, 0))) {
        r = "hook_delegated";
    }
    return (target_mode && r != NULL) ? "branch_config_delegated" : r;
}

static CLEFT_WT_COLD void set_cancel_signals(bool install, struct sigaction old_sa[3]) {
    static const int sigs[3] = {SIGINT, SIGTERM, SIGHUP};
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = cleft_sig_handler;
    if (install) {
        g_cleft_cancel = 0;
    }
    for (int i = 0; i < 3; i++) {
        sigaction(sigs[i], install ? &sa : &old_sa[i], install ? &old_sa[i] : NULL);
    }
}

static CLEFT_WT_NOINLINE bool join_branch_reflog_path(
    const char *common_dir,
    const char *target_full_ref,
    char *out,
    size_t out_sz
) {
    char logs_dir[CLEFT_PATH_MAX];
    return cleft_path_join(logs_dir, sizeof(logs_dir), common_dir, "logs") == CLEFT_OK &&
           cleft_path_join(out, out_sz, logs_dir, target_full_ref) == CLEFT_OK;
}

static CLEFT_WT_COLD bool reflog_path_writable(
    const char *full_log,
    bool log_exists,
    const struct stat *log_st
) {
    if (log_exists) {
        return S_ISREG(log_st->st_mode) && access(full_log, W_OK) == 0;
    }
    char dir[CLEFT_PATH_MAX];
    struct stat anc_st;
    return cleft_path_dirname(full_log, dir, sizeof(dir)) == CLEFT_OK &&
           find_existing_ancestor_dir(dir, dir, sizeof(dir), &anc_st) == CLEFT_OK &&
           access(dir, W_OK) == 0;
}

static CLEFT_WT_NOINLINE bool branch_moved_since(
    const cleft_repo *repo,
    cleft_hash_alg alg,
    bool detach,
    bool create_new_branch,
    const char *target_full_ref,
    const cleft_oid *target_commit
) {
    if (detach || create_new_branch || target_full_ref[0] == '\0') {
        return false;
    }
    cleft_oid cur_branch_oid;
    return cleft_refs_resolve_ref(repo->git_dir, repo->common_dir, alg, target_full_ref, &cur_branch_oid) != CLEFT_OK ||
           !cleft_oid_eq(&cur_branch_oid, target_commit);
}

static CLEFT_WT_NOINLINE int check_target_branch_available(
    const cleft_repo *repo,
    const cleft_config *cfg,
    const cleft_add_opts *opts,
    const char *target_full_ref,
    const char *target_short_branch,
    bool create_new_branch,
    bool overwrite_branch,
    bool check_df
) {
    if (check_df && cleft_refs_is_symref(repo->common_dir, target_full_ref)) {
        return CLEFT_ERR_FALLBACK;
    }
    if (create_new_branch) {
        if (check_df && cleft_refs_has_df_conflict(repo->common_dir, target_full_ref)) {
            (void)fatal_err("cannot lock ref '%s': ref conflict", target_full_ref);
            return CLEFT_ERR_EXISTS;
        }
        if (!overwrite_branch && cleft_refs_branch_exists(repo->common_dir, target_full_ref)) {
            (void)fatal_err("a branch named '%s' already exists", target_short_branch);
            return CLEFT_ERR_EXISTS;
        }
    }
    if (overwrite_branch || opts->force == 0) {
        char holder[CLEFT_PATH_MAX];
        if (check_branch_in_use(repo, cfg, target_full_ref, holder, sizeof(holder)) != CLEFT_OK) {
            (void)fatal_err(
                overwrite_branch
                    ? "cannot force update the branch '%s' used by worktree at '%s'"
                    : "'%s' is already used by worktree at '%s'",
                target_short_branch,
                holder
            );
            return CLEFT_ERR_EXISTS;
        }
    }
    return CLEFT_OK;
}

static CLEFT_WT_COLD bool target_tree_has_delegated_hook(const cleft_config *cfg, const cleft_plan *plan) {
    if (cfg->hooks_path[0] == '\0' || cfg->hooks_path[0] == '/') {
        return false;
    }
    const char *hp = cfg->hooks_path;
    while (hp[0] == '.' && hp[1] == '/') {
        hp += 2;
    }
    size_t hlen = strlen(hp);
    while (hlen > 0 && hp[hlen - 1] == '/') {
        hlen--;
    }
    bool is_dot = hlen == 0 || (hlen == 1 && hp[0] == '.');
    static const char *const names[2] = {"post-index-change", "reference-transaction"};
    char h[2][CLEFT_PATH_MAX];
    bool ok[2];
    for (int k = 0; k < 2; k++) {
        if (is_dot) {
            cleft_copy_cstr(h[k], sizeof(h[k]), names[k]);
            ok[k] = true;
        } else {
            ok[k] = cleft_path_join(h[k], sizeof(h[k]), hp, names[k]) == CLEFT_OK;
        }
    }
    for (size_t pi = 0; pi < plan->count; pi++) {
        const cleft_target_entry *pe = &plan->entries[pi];
        if ((pe->mode & 0111u) == 0 && !S_ISLNK(pe->mode)) {
            continue;
        }
        if ((ok[0] && strcmp(pe->path, h[0]) == 0) || (ok[1] && strcmp(pe->path, h[1]) == 0)) {
            return true;
        }
        if (!is_dot && S_ISLNK(pe->mode) && pe->path_len > 0 && pe->path_len <= hlen &&
            memcmp(hp, pe->path, pe->path_len) == 0 &&
            (pe->path_len == hlen || hp[pe->path_len] == '/')) {
            return true;
        }
    }
    return false;
}

typedef struct {
    char admin_dir[CLEFT_PATH_MAX];
    char wt_lock_path[CLEFT_PATH_MAX];
    bool wt_lock_held;
    bool branch_created;
    bool dest_created;
    bool admin_created;
    int fail_exit_code;
    const char *cleanup_del_reason;
} wt_reg_state;

static CLEFT_WT_COLD int register_worktree_git(
    const cleft_repo *repo,
    const cleft_config *cfg,
    const cleft_add_opts *opts,
    const char *repo_cwd,
    const char *dest_abs,
    const char *planned_admin,
    bool check_admin_change,
    bool relative,
    bool detach,
    bool create_new_branch,
    bool overwrite_branch,
    const char *target_full_ref,
    const char *target_short_branch,
    const cleft_oid *target_commit,
    wt_reg_state *rs
) {
    char target_hex[CLEFT_OID_MAX_HEXSZ + 1];
    cleft_oid_to_hex(target_commit, target_hex);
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
        rs->fail_exit_code = grc;
        return CLEFT_ERR_GENERIC;
    }
    rs->dest_created = true;
    if (create_new_branch && !overwrite_branch) {
        rs->branch_created = true;
    }
    cleft_repo new_repo;
    if (cleft_repo_discover(dest_abs, &new_repo) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }
    cleft_copy_cstr(rs->admin_dir, sizeof(rs->admin_dir), new_repo.git_dir);
    rs->admin_created = true;
    if (check_admin_change && planned_admin[0] != '\0' && strcmp(rs->admin_dir, planned_admin) != 0) {
        rs->cleanup_del_reason = "admin_dir_changed";
        return CLEFT_ERR_FALLBACK;
    }
    if (branch_moved_since(repo, cfg->hash_alg, detach, create_new_branch, target_full_ref, target_commit)) {
        rs->cleanup_del_reason = "branch_moved_concurrently";
        return CLEFT_ERR_FALLBACK;
    }
    return CLEFT_OK;
}

static CLEFT_WT_COLD int register_worktree_native(
    const cleft_repo *repo,
    const cleft_config *cfg,
    const cleft_config_extra *cfg_extra,
    const cleft_add_opts *opts,
    const char *dest_abs,
    const char *planned_admin,
    bool check_admin_change,
    bool detach,
    bool create_new_branch,
    bool overwrite_branch,
    const char *target_full_ref,
    const char *target_short_branch,
    const cleft_oid *target_commit,
    wt_reg_state *rs
) {
    if (acquire_wt_lock(repo->common_dir, rs->wt_lock_path, sizeof(rs->wt_lock_path)) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }
    rs->wt_lock_held = true;

    bool locked_now = false;
    if (check_existing_registered_worktree(repo->common_dir, dest_abs, &locked_now) != CLEFT_OK) {
        rs->fail_exit_code = fatal_err("'%s' is already registered as a worktree", opts->dest_path);
        return CLEFT_ERR_EXISTS;
    }

    if (!detach && target_full_ref[0] != '\0') {
        int brc = check_target_branch_available(
            repo, cfg, opts, target_full_ref, target_short_branch, create_new_branch, overwrite_branch, false
        );
        if (brc != CLEFT_OK) {
            rs->fail_exit_code = 128;
            return brc;
        }
    }

    const char *bname = path_basename_ptr(dest_abs);
    if (find_or_create_admin_dir(repo->common_dir, bname, true, rs->admin_dir, sizeof(rs->admin_dir)) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }
    rs->admin_created = true;
    if (check_admin_change && planned_admin[0] != '\0' && strcmp(rs->admin_dir, planned_admin) != 0) {
        rs->cleanup_del_reason = "admin_dir_changed";
        return CLEFT_ERR_FALLBACK;
    }

    if (write_joined_file(rs->admin_dir, "locked", "initializing\n", 13) != CLEFT_OK ||
        mkdir(dest_abs, 0777) != 0) {
        return CLEFT_ERR_IO;
    }
    rs->dest_created = true;

    char dotgit_path[CLEFT_PATH_MAX];
    if (cleft_path_join(dotgit_path, sizeof(dotgit_path), dest_abs, ".git") != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    if (write_joined_fmt(rs->admin_dir, "gitdir", "%s\n", dotgit_path) != CLEFT_OK ||
        write_joined_file(rs->admin_dir, "commondir", "../..\n", 6) != CLEFT_OK ||
        write_joined_fmt(dest_abs, ".git", "gitdir: %s\n", rs->admin_dir) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }

    if (create_new_branch) {
        cleft_oid old_branch_oid;
        bool had_old_branch = overwrite_branch &&
            cleft_refs_resolve_ref(repo->git_dir, repo->common_dir, cfg->hash_alg, target_full_ref, &old_branch_oid) == CLEFT_OK;
        char full_log[CLEFT_PATH_MAX];
        bool need_log = false;
        if (join_branch_reflog_path(repo->common_dir, target_full_ref, full_log, sizeof(full_log))) {
            struct stat log_st;
            bool log_exists = stat(full_log, &log_st) == 0;
            bool want_log = log_exists || (cfg_extra->log_all_ref_updates_explicit
                ? cfg_extra->log_all_ref_updates
                : !repo->is_bare);
            need_log = want_log && (!had_old_branch || !cleft_oid_eq(&old_branch_oid, target_commit));
            if (need_log && !reflog_path_writable(full_log, log_exists, &log_st)) {
                rs->cleanup_del_reason = "reflog_unwritable";
                return CLEFT_ERR_FALLBACK;
            }
        }
        if (cleft_refs_write_branch(repo->common_dir, target_full_ref, target_commit, overwrite_branch) != CLEFT_OK) {
            rs->fail_exit_code = fatal_err("a branch named '%s' already exists", target_short_branch);
            return CLEFT_ERR_EXISTS;
        }
        rs->branch_created = !had_old_branch;
        if (need_log) {
            char rmsg[512];
            const char *from_desc = opts->commit_ish != NULL ? opts->commit_ish : "HEAD";
            snprintf(rmsg, sizeof(rmsg), had_old_branch ? "branch: Reset to %s" : "branch: Created from %s", from_desc);
            if (append_reflog_entry(full_log, cfg->hash_alg, had_old_branch ? &old_branch_oid : NULL, target_commit, rmsg, false) != CLEFT_OK) {
                if (had_old_branch) {
                    (void)cleft_refs_write_branch(repo->common_dir, target_full_ref, &old_branch_oid, true);
                }
                return CLEFT_ERR_IO;
            }
        }
    }

    char head_hex[CLEFT_OID_MAX_HEXSZ + 1];
    if (detach) {
        cleft_oid_to_hex(target_commit, head_hex);
    }
    if (write_joined_fmt(
            rs->admin_dir,
            "HEAD",
            detach ? "%s\n" : "ref: %s\n",
            detach ? head_hex : target_full_ref) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }

    if (branch_moved_since(repo, cfg->hash_alg, detach, create_new_branch, target_full_ref, target_commit)) {
        rs->cleanup_del_reason = "branch_moved_concurrently";
        return CLEFT_ERR_FALLBACK;
    }

    (void)unlink(rs->wt_lock_path);
    rs->wt_lock_held = false;

    if (!cfg_extra->log_all_ref_updates_explicit || cfg_extra->log_all_ref_updates) {
        (void)write_reflog_head(rs->admin_dir, cfg->hash_alg, target_commit);
    }

    if (cfg->worktree_config) {
        char src_wt_cfg[CLEFT_PATH_MAX];
        char dst_wt_cfg[CLEFT_PATH_MAX];
        if (cleft_path_join(src_wt_cfg, sizeof(src_wt_cfg), repo->git_dir, "config.worktree") == CLEFT_OK &&
            cleft_path_join(dst_wt_cfg, sizeof(dst_wt_cfg), rs->admin_dir, "config.worktree") == CLEFT_OK) {
            copy_worktree_config_filtered(src_wt_cfg, dst_wt_cfg);
        }
    }
    if (cfg->sparse_checkout) {
        char src_sc[CLEFT_PATH_MAX];
        char dst_info[CLEFT_PATH_MAX];
        uint8_t *sc_raw = NULL;
        size_t sc_len = 0;
        const char *sc_dirs[2] = {repo->git_dir, repo->common_dir};
        for (int k = 0; k < 2 && sc_raw == NULL; k++) {
            if (cleft_path_join(src_sc, sizeof(src_sc), sc_dirs[k], "info/sparse-checkout") == CLEFT_OK) {
                (void)cleft_read_entire_file(src_sc, &sc_raw, &sc_len);
            }
        }
        if (sc_raw != NULL) {
            if (cleft_path_join(dst_info, sizeof(dst_info), rs->admin_dir, "info") == CLEFT_OK &&
                cleft_mkdir_p(dst_info, 0777) == CLEFT_OK) {
                (void)write_joined_file(dst_info, "sparse-checkout", sc_raw, sc_len);
            }
            free(sc_raw);
        }
    }
    return CLEFT_OK;
}

static CLEFT_WT_COLD const char *upstream_ref_for_new_branch(
    const cleft_add_opts *opts,
    const cleft_config_extra *src_extra,
    const char *resolved_branch_ref,
    const char *source_head_full_ref,
    const char *target_short_branch
) {
    const char *up_ref = resolved_branch_ref;
    if (up_ref[0] == '\0' &&
        (opts->commit_ish == NULL || strcmp(opts->commit_ish, "HEAD") == 0 || strcmp(opts->commit_ish, "@") == 0) &&
        strncmp(source_head_full_ref, "refs/heads/", 11) == 0) {
        up_ref = source_head_full_ref;
    }
    bool is_remote = false;
    if (strncmp(up_ref, "refs/remotes/", 13) == 0) {
        const char *rslash = strchr(up_ref + 13, '/');
        if (rslash != NULL) {
            size_t rlen = (size_t)(rslash - (up_ref + 13));
            size_t pos = 0;
            while (pos < src_extra->configured_remotes_len) {
                const char *nl = memchr(src_extra->configured_remotes + pos, '\n', src_extra->configured_remotes_len - pos);
                size_t elen = nl != NULL ? (size_t)(nl - (src_extra->configured_remotes + pos)) : (src_extra->configured_remotes_len - pos);
                if (elen == rlen && memcmp(src_extra->configured_remotes + pos, up_ref + 13, rlen) == 0) {
                    is_remote = true;
                    break;
                }
                pos += elen + 1;
            }
        }
    }
    bool is_local = strncmp(up_ref, "refs/heads/", 11) == 0;
    if (src_extra->auto_setup_merge == CLEFT_ASM_TRUE) {
        return is_remote ? up_ref : NULL;
    }
    if (src_extra->auto_setup_merge == CLEFT_ASM_ALWAYS) {
        return (is_remote || is_local) ? up_ref : NULL;
    }
    if (src_extra->auto_setup_merge == CLEFT_ASM_SIMPLE && is_remote) {
        const char *slash = strchr(up_ref + 13, '/');
        if (slash != NULL && strcmp(slash + 1, target_short_branch) == 0) {
            return up_ref;
        }
    }
    return NULL;
}

static CLEFT_WT_COLD int run_set_upstream(
    const char *repo_cwd,
    const char *up_ref,
    const char *target_short_branch
) {
    char up_arg[CLEFT_PATH_MAX + 24];
    snprintf(up_arg, sizeof(up_arg), "--set-upstream-to=%s", up_ref);
    const char *up_argv[] = {"branch", "-q", up_arg, target_short_branch, NULL};
    return cleft_run_git(repo_cwd, up_argv, NULL, NULL, NULL, 0);
}

static CLEFT_WT_COLD void finalize_worktree_lock(const char *admin_dir, const cleft_add_opts *opts) {
    char lock_file[CLEFT_PATH_MAX];
    if (cleft_path_join(lock_file, sizeof(lock_file), admin_dir, "locked") != CLEFT_OK) {
        return;
    }
    if (!opts->lock) {
        (void)unlink(lock_file);
        return;
    }
    const char *reason = opts->lock_reason != NULL ? opts->lock_reason : "";
    size_t rlen = strlen(reason);
    if (rlen == 0) {
        (void)cleft_write_file_atomic(lock_file, "", 0, 0666);
        return;
    }
    char *lbuf = malloc(rlen + 2);
    if (lbuf != NULL) {
        memcpy(lbuf, reason, rlen);
        lbuf[rlen] = '\n';
        (void)cleft_write_file_atomic(lock_file, lbuf, rlen + 1, 0666);
        free(lbuf);
    }
}

static CLEFT_WT_COLD void emit_add_summary(
    cleft_odb *odb,
    const cleft_add_opts *opts,
    const char *dest_abs,
    const cleft_oid *target_commit,
    const char *target_short_branch,
    bool detach,
    bool create_new_branch,
    const cleft_stats *stats,
    int hook_rc
) {
    if (opts->json_output) {
        if (hook_rc != 0) {
            emit_json_error("cleft", hook_rc, NULL, "post-checkout hook failed");
        } else {
            emit_json_result(dest_abs, target_commit, target_short_branch, detach, stats, "cleft");
        }
    } else if (!opts->quiet) {
        char hex[CLEFT_OID_MAX_HEXSZ + 1];
        cleft_oid_to_hex(target_commit, hex);
        char short7[8];
        memcpy(short7, hex, 7);
        short7[7] = '\0';
        char subj[256];
        extract_commit_subject(odb, target_commit, subj, sizeof(subj));
        fprintf(
            stderr,
            detach
                ? "Preparing worktree (detached HEAD %s)\n"
                : (create_new_branch ? "Preparing worktree (new branch '%s')\n" : "Preparing worktree (checking out '%s')\n"),
            detach ? short7 : target_short_branch
        );
        fprintf(stderr, "HEAD is now at %s %s\n", short7, subj);
    }
}

CLEFT_WT_COLD int cleft_cmd_add(const cleft_add_opts *opts) {
    double t_start = cleft_now_ms();
    cleft_bump_nofile();

    if (opts->dest_path == NULL || opts->dest_path[0] == '\0') {
        return fatal_err("missing worktree path");
    }
    if (opts->detach && opts->new_branch != NULL) {
        return fatal_err("options '-b', '-B', and '--detach' cannot be used together");
    }
    const char *del_reason = preflight_delegate_reason(opts);
    if (del_reason != NULL) {
        goto pre_delegate;
    }

    cleft_repo repo;
    if (cleft_repo_discover(NULL, &repo) != CLEFT_OK) {
        return fatal_err("not a git repository (or any of the parent directories): .git");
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
    del_reason = config_delegate_reason(&src_cfg, &src_extra, repo.common_dir, repo_cwd, false);
    if (del_reason != NULL) {
        goto pre_delegate;
    }
    cleft_config cfg = src_cfg;
    cleft_config_extra cfg_extra = src_extra;

    char dest_abs[CLEFT_PATH_MAX];
    if (cleft_path_make_abs(opts->dest_path, dest_abs, sizeof(dest_abs)) != CLEFT_OK) {
        return fatal_err("invalid destination path");
    }

    struct stat dst_st;
    if (lstat(dest_abs, &dst_st) == 0) {
        del_reason = "existing_destination";
        goto pre_delegate;
    }

    char canon_check[CLEFT_PATH_MAX];
    canonicalize_path_best(dest_abs, canon_check, sizeof(canon_check));
    bool reg_locked = false;
    if (check_existing_registered_worktree(repo.common_dir, canon_check, &reg_locked) != CLEFT_OK) {
        if (opts->force < (reg_locked ? 2 : 1)) {
            return fatal_err(
                "'%s' is a missing but %s worktree;\nuse 'add %s' to override, or %s'prune' or 'remove' to clear",
                opts->dest_path,
                reg_locked ? "locked" : "already registered",
                reg_locked ? "-f -f" : "-f",
                reg_locked ? "'unlock' and " : ""
            );
        }
        del_reason = "missing_registered_worktree";
        goto pre_delegate;
    }

    char dest_parent[CLEFT_PATH_MAX];
    if (cleft_path_dirname(dest_abs, dest_parent, sizeof(dest_parent)) != CLEFT_OK) {
        return fatal_err("invalid destination parent");
    }

    char probe_dest_dir[CLEFT_PATH_MAX];
    struct stat dest_parent_st;
    if (find_existing_ancestor_dir(dest_parent, probe_dest_dir, sizeof(probe_dest_dir), &dest_parent_st) != CLEFT_OK) {
        del_reason = "dest_parent_stat";
pre_delegate:
        return delegate_git_worktree_add(opts, del_reason, t_start);
    }

    cleft_donor_wt donors[MAX_DONORS];
    size_t donor_count = load_donors(&repo, &cfg, dest_parent_st.st_dev, cfg.hash_alg, donors);
    if (repo.is_bare && donor_count == 0) {
        del_reason = "bare_repo_no_donor";
        goto pre_odb_delegate;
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
        del_reason = probe.detail[0] != '\0' ? probe.detail : "cow_unsupported";
        goto pre_odb_delegate;
    }

    bool relative = opts->relative_paths_explicit ? opts->relative_paths_value : cfg.relative_worktrees;
    bool delegate_reg = relative;

    cleft_stats stats;
    memset(&stats, 0, sizeof(stats));
    double t_after_preflight = cleft_now_ms();
    stats.ms_preflight = t_after_preflight - t_start;

    cleft_odb odb;
    if (cleft_odb_open(&odb, repo.common_dir, cfg.hash_alg) != CLEFT_OK) {
        del_reason = "odb_open_failed";
pre_odb_delegate:
        free_donors(donors, donor_count);
        return delegate_git_worktree_add(opts, del_reason, t_start);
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

    const char *branch_src = NULL;
    if (opts->new_branch != NULL) {
        detach = false;
        create_new_branch = true;
        overwrite_branch = opts->force_branch;
        branch_src = opts->new_branch;
    } else if (!detach && opts->commit_ish == NULL) {
        branch_src = path_basename_ptr(dest_abs);
    } else if (!detach && opts->commit_ish != NULL &&
               strncmp(opts->commit_ish, "refs/", 5) != 0 &&
               cleft_refs_branch_exists(repo.common_dir, opts->commit_ish)) {
        branch_src = opts->commit_ish;
    }
    if (branch_src != NULL) {
        cleft_copy_cstr(target_short_branch, sizeof(target_short_branch), branch_src);
        snprintf(target_full_ref, sizeof(target_full_ref), "refs/heads/%s", branch_src);
        if (opts->new_branch == NULL) {
            if (opts->commit_ish != NULL || cleft_refs_branch_exists(repo.common_dir, target_full_ref)) {
                create_new_branch = false;
                spec = target_full_ref;
            } else if (src_extra.guess_remote) {
                odb_del_reason = "guess_remote";
                goto odb_delegate;
            } else {
                create_new_branch = true;
                spec = "HEAD";
            }
        }
    }

    int odb_fail_rc = 128;
    if (create_new_branch && !cleft_refs_is_valid_branch_name(target_short_branch)) {
        (void)fatal_err("'%s' is not a valid branch name", target_short_branch);
        goto odb_fail_128;
    }
    if (opts->new_branch != NULL && opts->commit_ish != NULL &&
        is_ambiguous_start_point(repo.git_dir, repo.common_dir, cfg.hash_alg, opts->commit_ish)) {
        (void)fatal_err("ambiguous object name: '%s'", opts->commit_ish);
        odb_fail_rc = 255;
        goto odb_fail_128;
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
        (void)fatal_err("invalid reference: %s", spec);
        goto odb_fail_128;
    }

    if (opts->new_branch == NULL && !detach && opts->commit_ish != NULL && target_full_ref[0] == '\0') {
        if (strncmp(resolved_branch_ref, "refs/heads/", 11) == 0 &&
            strcmp(resolved_branch_ref + 11, opts->commit_ish) == 0) {
            cleft_copy_cstr(target_full_ref, sizeof(target_full_ref), resolved_branch_ref);
            cleft_copy_cstr(target_short_branch, sizeof(target_short_branch), resolved_branch_ref + 11);
        } else {
            detach = true;
        }
    }

    const char *up_ref = NULL;
    if (create_new_branch && !(opts->track_explicit && !opts->track_value)) {
        if (src_extra.auto_setup_merge == CLEFT_ASM_INHERIT) {
            odb_del_reason = "auto_setup_merge_inherit";
            goto odb_delegate;
        }
        if (src_extra.has_custom_fetch && src_extra.auto_setup_merge != CLEFT_ASM_FALSE) {
            odb_del_reason = "custom_fetch_tracking";
            goto odb_delegate;
        }
        up_ref = upstream_ref_for_new_branch(opts, &src_extra, resolved_branch_ref, source_head_full_ref, target_short_branch);
        if (up_ref != NULL && joined_lstat_exists(repo.common_dir, "config.lock")) {
            odb_del_reason = "config_locked";
            goto odb_delegate;
        }
    }

    char planned_admin[CLEFT_PATH_MAX] = {0};
    if (src_extra.has_onbranch_include || src_extra.has_gitdir_include) {
        const char *match_gd = repo.git_dir;
        if (find_or_create_admin_dir(repo.common_dir, path_basename_ptr(dest_abs), false, planned_admin, sizeof(planned_admin)) == CLEFT_OK) {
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
        odb_del_reason = config_delegate_reason(&cfg, &cfg_extra, repo.common_dir, repo_cwd, true);
        if (odb_del_reason != NULL) {
            goto odb_delegate;
        }
    }

    if (!detach && target_full_ref[0] != '\0') {
        int brc = check_target_branch_available(
            &repo, &cfg, opts, target_full_ref, target_short_branch, create_new_branch, overwrite_branch, true
        );
        if (brc == CLEFT_ERR_FALLBACK) {
            odb_del_reason = "symref_branch";
            goto odb_delegate;
        }
        if (brc != CLEFT_OK) {
            goto odb_fail_128;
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

    if (target_tree_has_delegated_hook(&cfg, &plan)) {
        cleft_plan_free(&plan);
        odb_del_reason = "target_tree_hook";
        goto odb_delegate;
    }

    if (cleft_mkdir_p(dest_parent, 0777) != CLEFT_OK) {
        cleft_plan_free(&plan);
        (void)fatal_err("could not create parent directory '%s'", dest_parent);
        goto odb_fail_128;
    }

    char real_parent[CLEFT_PATH_MAX];
    if (cleft_path_realpath(dest_parent, real_parent, sizeof(real_parent)) == CLEFT_OK) {
        const char *base = path_basename_ptr(dest_abs);
        char canon_dest[CLEFT_PATH_MAX];
        if (base != NULL && base[0] != '\0' &&
            cleft_path_join(canon_dest, sizeof(canon_dest), real_parent, base) == CLEFT_OK) {
            cleft_copy_cstr(dest_parent, sizeof(dest_parent), real_parent);
            cleft_copy_cstr(dest_abs, sizeof(dest_abs), canon_dest);
        }
    }

    double t_after_plan = cleft_now_ms();
    stats.ms_plan = t_after_plan - t_after_preflight;

    struct sigaction old_sa[3];
    set_cancel_signals(true, old_sa);

    wt_reg_state rs;
    memset(&rs, 0, sizeof(rs));
    rs.cleanup_del_reason = "materialize_fallback";
    bool check_admin_change = src_extra.has_gitdir_include || cfg_extra.has_gitdir_include;

    if (delegate_reg) {
        rc = register_worktree_git(
            &repo, &cfg, opts, repo_cwd, dest_abs, planned_admin, check_admin_change,
            relative, detach, create_new_branch, overwrite_branch,
            target_full_ref, target_short_branch, &target_commit, &rs
        );
    } else {
        rc = register_worktree_native(
            &repo, &cfg, &cfg_extra, opts, dest_abs, planned_admin, check_admin_change,
            detach, create_new_branch, overwrite_branch,
            target_full_ref, target_short_branch, &target_commit, &rs
        );
    }
    if (rc != CLEFT_OK) {
        goto cleanup_fail;
    }

    {
        char oh[CLEFT_OID_MAX_HEXSZ + 1];
        cleft_oid_to_hex(&target_commit, oh);
        (void)write_joined_fmt(rs.admin_dir, "ORIG_HEAD", "%s\n", oh);
    }

    if (up_ref != NULL) {
        int uprc = run_set_upstream(repo_cwd, up_ref, target_short_branch);
        if (uprc != 0) {
            rs.fail_exit_code = uprc > 0 ? uprc : 128;
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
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
    if (cleft_path_join(admin_index, sizeof(admin_index), rs.admin_dir, "index") != CLEFT_OK) {
        rc = CLEFT_ERR_FORMAT;
        goto cleanup_fail;
    }

    if (write_plan_index(admin_index, index_ver, cfg.hash_alg, &plan) != CLEFT_OK) {
        rc = CLEFT_ERR_IO;
        goto cleanup_fail;
    }

    if (plan.attr_checkout_count > 0) {
        if (run_attr_checkout_hybrid(rs.admin_dir, dest_abs, &plan) != CLEFT_OK ||
            write_plan_index(admin_index, index_ver, cfg.hash_alg, &plan) != CLEFT_OK) {
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
        }
    }

    if (branch_moved_since(&repo, cfg.hash_alg, detach, create_new_branch, target_full_ref, &target_commit)) {
        rs.cleanup_del_reason = "branch_moved_concurrently";
        rc = CLEFT_ERR_FALLBACK;
        goto cleanup_fail;
    }

    double t_after_idx = cleft_now_ms();
    stats.ms_index = t_after_idx - t_after_mat;

    if (!delegate_reg) {
        finalize_worktree_lock(rs.admin_dir, opts);
    }

    bool do_include = opts->include_explicit ? opts->include_ignored : cfg.auto_include;
    if (do_include && !repo.is_bare && repo.top_level[0] != '\0') {
        (void)apply_include_file(repo.top_level, repo.git_dir, dest_abs, rs.admin_dir, cfg.hash_alg, &stats.included_entries);
    }

    int hook_rc = 0;
    char post_checkout_hook[CLEFT_PATH_MAX];
    if (hook_exists_exec(&src_cfg, repo.common_dir, repo_cwd, "post-checkout", post_checkout_hook, sizeof(post_checkout_hook))) {
        hook_rc = run_post_checkout_hook(post_checkout_hook, dest_abs, cfg.hash_alg, &target_commit, opts->json_output);
    }

    set_cancel_signals(false, old_sa);
    stats.ms_total = cleft_now_ms() - t_start;
    emit_add_summary(&odb, opts, dest_abs, &target_commit, target_short_branch, detach, create_new_branch, &stats, hook_rc);

    cleft_plan_free(&plan);
    free_donors(donors, donor_count);
    cleft_odb_close(&odb);
    return hook_rc;

cleanup_fail:
    if (rs.wt_lock_held) {
        (void)unlink(rs.wt_lock_path);
    }
    if (rs.dest_created) {
        (void)cleft_rm_rf(dest_abs);
    }
    if (rs.admin_created && rs.admin_dir[0] != '\0') {
        (void)cleft_rm_rf(rs.admin_dir);
    }
    if (rs.branch_created && target_full_ref[0] != '\0') {
        (void)cleft_refs_delete_branch(repo.common_dir, target_full_ref);
        char full_blog[CLEFT_PATH_MAX];
        if (join_branch_reflog_path(repo.common_dir, target_full_ref, full_blog, sizeof(full_blog))) {
            (void)unlink(full_blog);
        }
    }
    set_cancel_signals(false, old_sa);

    int sig_caught = (int)g_cleft_cancel;
    cleft_plan_free(&plan);
    free_donors(donors, donor_count);
    cleft_odb_close(&odb);

    if (sig_caught != 0) {
        raise(sig_caught);
        return 128 + sig_caught;
    }
    if (rs.fail_exit_code != 0) {
        return rs.fail_exit_code;
    }
    if (rc == CLEFT_ERR_NOTFOUND || rc == CLEFT_ERR_FORMAT) {
        return fatal_err("failed to materialize worktree");
    }
    return delegate_git_worktree_add(opts, rs.cleanup_del_reason, t_start);

odb_delegate:
    free_donors(donors, donor_count);
    cleft_odb_close(&odb);
    return delegate_git_worktree_add(opts, odb_del_reason, t_start);

odb_fail_128:
    free_donors(donors, donor_count);
    cleft_odb_close(&odb);
    return odb_fail_rc;
}

CLEFT_WT_COLD int cleft_cmd_include(const char *dest_wt_path, bool json_output) {
    cleft_repo repo;
    if (cleft_repo_discover(NULL, &repo) != CLEFT_OK || repo.is_bare) {
        return fatal_err("not in a git worktree");
    }
    cleft_config cfg;
    (void)cleft_config_load(repo.git_dir, repo.common_dir, repo.top_level, &cfg);
    char dest_abs[CLEFT_PATH_MAX];
    if (cleft_path_realpath(dest_wt_path, dest_abs, sizeof(dest_abs)) != CLEFT_OK) {
        return fatal_err("destination path '%s' does not exist", dest_wt_path);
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
        append_json_kv_str(&j, "{\"ok\":true,\"path\":", dest_abs);
        (void)cleft_buf_appendf(&j, ",\"included_entries\":%llu}\n", (unsigned long long)count);
        flush_json_buf(&j);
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
    int idx_ver = cfg.index_version_explicit ? cfg.index_version : 4;
    const char *obj_fmt = cfg.hash_alg == CLEFT_HASH_SHA256 ? "sha256" : "sha1";

    static const char *const k_tf[2] = {"false", "true"};
    static const char *const k_yn[2] = {"no", "yes"};
    if (json_output) {
        cleft_buf j;
        cleft_buf_init(&j);
        (void)cleft_buf_appendf(&j, "{\"version\":\"%s\",\"cow_supported\":%s", CLEFT_VERSION, k_tf[probe.supported]);
        append_json_kv_str(&j, ",\"filesystem\":", probe.fs_type);
        (void)cleft_buf_appendf(
            &j,
            ",\"extent_shared_verified\":%s,\"case_sensitive\":%s,\"rlimit_nofile\":%ld,"
            "\"in_git_repo\":%s,\"index_version_default\":%d,\"object_format\":\"%s\"",
            k_tf[probe.extent_shared_verified],
            k_tf[probe.case_sensitive],
            probe.rlimit_nofile,
            k_tf[in_repo],
            idx_ver,
            obj_fmt
        );
        append_json_kv_str(&j, ",\"detail\":", probe.detail);
        (void)cleft_buf_append_str(&j, "}\n");
        flush_json_buf(&j);
    } else {
        printf(
            "cleft %s\n"
            "filesystem:       %s\n"
            "cow_supported:    %s (%s)\n"
            "extent_verified:  %s\n"
            "case_sensitive:   %s\n"
            "rlimit_nofile:    %ld\n"
            "index_version:    %d%s\n",
            CLEFT_VERSION,
            probe.fs_type,
            k_yn[probe.supported],
            probe.detail,
            k_yn[probe.extent_shared_verified],
            k_yn[probe.case_sensitive],
            probe.rlimit_nofile,
            idx_ver,
            cfg.index_version_explicit ? " (configured)" : " (default v4)"
        );
        if (in_repo) {
            printf("object_format:    %s\n", obj_fmt);
        }
    }
    return 0;
}
