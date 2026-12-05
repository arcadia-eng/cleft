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
#include <poll.h>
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





static CLEFT_WT_NOINLINE int write_joined_file(const char *dir, const char *name, const void *data, size_t len) {
    char *p = cleft_path_join_alloc(dir, name);
    if (p == NULL) {
        return CLEFT_ERR_FORMAT;
    }
    int rc = cleft_write_file_atomic(p, data, len, 0666);
    free(p);
    return rc;
}

static CLEFT_WT_NOINLINE __attribute__((format(printf, 3, 4))) int write_joined_fmt(
    const char *dir,
    const char *name,
    const char *fmt,
    ...
) {
    cleft_buf b;
    cleft_buf_init(&b);
    va_list ap;
    va_start(ap, fmt);
    int rc = cleft_buf_vappendf(&b, fmt, ap);
    va_end(ap);
    if (rc == CLEFT_OK) {
        rc = write_joined_file(dir, name, b.data != NULL ? b.data : "", b.len);
    }
    cleft_buf_free(&b);
    return rc;
}

static CLEFT_WT_COLD bool is_git_dir(const char *dir) {
    struct stat st;
    return cleft_joined_stat(dir, "HEAD", &st, true) && S_ISREG(st.st_mode);
}

static CLEFT_WT_NOINLINE int read_dotgit_gitdir(const char *dir, char *out, size_t out_sz) {
    char *buf = cleft_read_joined_trimmed_alloc(dir, ".git");
    if (buf == NULL) {
        return 0;
    }
    const char *gd = cleft_strip_key_prefix(buf, "gitdir:");
    int res = gd == NULL ? 0 : (cleft_path_join_rel(dir, gd, out, out_sz) ? 1 : -1);
    free(buf);
    return res;
}

static CLEFT_WT_COLD int resolve_common_dir(const char *git_dir, char *common_out, size_t common_sz) {
    char *rel = cleft_read_joined_trimmed_alloc(git_dir, "commondir");
    if (rel == NULL) {
        return cleft_path_realpath(git_dir, common_out, common_sz);
    }
    bool ok = cleft_path_join_rel(git_dir, rel, common_out, common_sz);
    free(rel);
    return ok ? cleft_path_realpath(common_out, common_out, common_sz) : CLEFT_ERR_FORMAT;
}

static CLEFT_WT_COLD size_t ceiling_prefix_len(const char *cur) {
    const char *env = cleft_getenv_nonempty("GIT_CEILING_DIRECTORIES");
    if (env == NULL) {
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
            ent[cleft_path_trim_len(ent)] = '\0';
            if (resolve_symlinks) {
                (void)cleft_path_realpath(ent, ent, sizeof(ent));
            }
            size_t nlen = cleft_path_trim_len(ent);
            if (nlen > best && cur_len > nlen && memcmp(cur, ent, nlen) == 0 && (nlen == 1 || cur[nlen] == '/')) {
                best = nlen;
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
    const char *across_env = cleft_getenv_nonempty("GIT_DISCOVERY_ACROSS_FILESYSTEM");
    bool across_fs = across_env != NULL && cleft_config_parse_bool(across_env, false);
    struct stat cur_st;
    bool have_dev = !across_fs && stat(cur, &cur_st) == 0;
    dev_t start_dev = have_dev ? cur_st.st_dev : 0;

    for (;;) {
        char dotgit[CLEFT_PATH_MAX];
        const char *found_gd = NULL;
        if (cleft_path_join(dotgit, sizeof(dotgit), cur, ".git") == CLEFT_OK) {
            struct stat st;
            if (stat(dotgit, &st) == 0) {
                if (S_ISDIR(st.st_mode) && is_git_dir(dotgit)) {
                    found_gd = dotgit;
                } else if (S_ISREG(st.st_mode)) {
                    int gr = read_dotgit_gitdir(cur, repo->common_dir, sizeof(repo->common_dir));
                    if (gr < 0) {
                        return CLEFT_ERR_FORMAT;
                    }
                    if (gr > 0) {
                        found_gd = repo->common_dir;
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
        size_t old_len = strlen(cur);
        if (strcmp(cur, "/") == 0 ||
            cleft_path_dirname(cur, cur, sizeof(cur)) != CLEFT_OK ||
            strlen(cur) == old_len ||
            (ceil_len > 0 && strlen(cur) <= ceil_len) ||
            (have_dev && (stat(cur, &cur_st) != 0 || cur_st.st_dev != start_dev))) {
            break;
        }
    }
    return CLEFT_ERR_NOTFOUND;
}

static CLEFT_WT_NOINLINE bool hook_exists_exec(const cleft_config *cfg, const char *common_dir, const char *top_level, const char *hook_name, char *path_out, size_t path_sz) {
    char hdir[CLEFT_PATH_MAX];
    if (cfg->hooks_path[0] != '\0') {
        if (cfg->hooks_path[0] != '/' && (top_level == NULL || top_level[0] == '\0')) {
            return false;
        }
        if (!cleft_path_join_rel(top_level, cfg->hooks_path, hdir, sizeof(hdir))) {
            return false;
        }
    } else if (cleft_path_join(hdir, sizeof(hdir), common_dir, "hooks") != CLEFT_OK) {
        return false;
    }
    if (cleft_path_join(hdir, sizeof(hdir), hdir, hook_name) != CLEFT_OK || access(hdir, X_OK) != 0) {
        return false;
    }
    if (path_out != NULL) {
        cleft_copy_cstr(path_out, path_sz, hdir);
    }
    return true;
}

static CLEFT_WT_COLD int run_post_checkout_hook(
    const char *hook_path,
    const char *dest_root,
    cleft_hash_alg alg,
    const cleft_oid *new_commit,
    bool redirect_stdout_to_stderr
) {
    char zero_hex[CLEFT_OID_MAX_HEXSZ + 1];
    char new_hex[CLEFT_OID_MAX_HEXSZ + 1];
    cleft_oid_zero_hex(alg, zero_hex);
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
        execvp(hook_path, sh_argv + 1);
        if (errno == ENOEXEC) {
            execvp("/bin/sh", sh_argv);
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
    const char *src_wt_real;
    const char *dst_wt;
    const cleft_index *src_idx;
    const cleft_index *dst_idx;
    const cleft_pattern_rule *rules;
    size_t rule_count;
    cleft_buf stdin_buf;
} inc_walk_ctx;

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
    const cleft_pattern_rule *rules,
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
        if ((int)r >= rule_idx &&
            cleft_gitignore_match_path(rules[r].pat, rel, rules[r].anchored, is_dir, rules[r].dir_only)) {
            included = !rules[r].negated;
            rule_idx = (int)r;
        }
    }
    *included_out = included;
    *rule_idx_out = rule_idx;
}

static bool any_rule_can_descend(const cleft_pattern_rule *rules, size_t rule_count, const char *dir_rel, int min_rule_idx) {
    for (size_t r = 0; r < rule_count; r++) {
        if (!rules[r].negated && (int)r > min_rule_idx &&
            cleft_gitignore_prefix_could_match(rules[r].pat, dir_rel, rules[r].anchored)) {
            return true;
        }
    }
    return false;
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
    if (depth > 0 &&
        (fstatat_is(dir_fd, ".git", 0) ||
         (fstatat_is(dir_fd, "HEAD", S_IFREG) && fstatat_is(dir_fd, "objects", S_IFDIR) &&
          (fstatat_is(dir_fd, "refs", S_IFDIR) || fstatat_is(dir_fd, "reftable", S_IFDIR))))) {
        return CLEFT_OK;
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
    char rel_buf[CLEFT_PATH_MAX];
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0 || strcmp(ent->d_name, ".git") == 0) {
            continue;
        }
        const char *rel = ent->d_name;
        if (rel_prefix[0] != '\0') {
            if (cleft_path_join(rel_buf, sizeof(rel_buf), rel_prefix, ent->d_name) != CLEFT_OK) {
                continue;
            }
            rel = rel_buf;
        }
        size_t rel_len = strlen(rel);
        struct stat st;
        if (!cleft_path_is_safe(rel, rel_len) || fstatat(dir_fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            continue;
        }
        bool is_dir = S_ISDIR(st.st_mode);
        if (!is_dir && !S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) {
            continue;
        }
        bool child_inc = false;
        int child_ridx = -1;
        eval_inc_rules(ctx->rules, ctx->rule_count, rel, is_dir, parent_included, parent_rule_idx, &child_inc, &child_ridx);
        if (is_dir) {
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
        if (!child_inc || index_contains_path(ctx->src_idx, rel) || index_contains_path(ctx->dst_idx, rel) ||
            strlen(ctx->dst_wt) + 1 + rel_len >= CLEFT_PATH_MAX ||
            cleft_joined_stat(ctx->dst_wt, rel, NULL, false)) {
            continue;
        }
        if (S_ISLNK(st.st_mode)) {
            char ltgt[CLEFT_PATH_MAX];
            ssize_t tl = readlinkat(dir_fd, ent->d_name, ltgt, sizeof(ltgt) - 1);
            if (tl <= 0) {
                continue;
            }
            ltgt[tl] = '\0';
            if (!cleft_symlink_within_root(ctx->src_wt_real, rel, ltgt)) {
                continue;
            }
        }
        rc = cleft_buf_append(&ctx->stdin_buf, rel, rel_len + 1);
        if (rc != CLEFT_OK) {
            break;
        }
    }
    closedir(d);
    return rc;
}

static CLEFT_WT_NOINLINE bool read_safe_include_file(const char *src_wt_real, const char *name, uint8_t **raw_out, size_t *len_out) {
    char inc_path[CLEFT_PATH_MAX];
    struct stat st;
    if (cleft_path_join(inc_path, sizeof(inc_path), src_wt_real, name) != CLEFT_OK ||
        lstat(inc_path, &st) != 0) {
        return false;
    }
    if (S_ISLNK(st.st_mode) &&
        (cleft_path_realpath(inc_path, inc_path, sizeof(inc_path)) != CLEFT_OK ||
         !cleft_path_is_within(src_wt_real, inc_path) ||
         stat(inc_path, &st) != 0)) {
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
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
    char (*b)[CLEFT_PATH_MAX] = malloc(4 * sizeof(*b));
    if (b == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    char *src_wt_real = b[0];
    char *p = b[1];
    char *src_item = b[2];
    char *dst_item = b[3];
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_path_realpath(src_wt, src_wt_real, CLEFT_PATH_MAX) != CLEFT_OK ||
        (!read_safe_include_file(src_wt_real, ".cleftinclude", &raw, &len) &&
         !read_safe_include_file(src_wt_real, ".worktreeinclude", &raw, &len))) {
        free(b);
        return CLEFT_OK;
    }
    cleft_pattern_rule *rules = NULL;
    size_t rule_count = 0;
    int prc = cleft_parse_pattern_rules(raw, len, 0u, &rules, &rule_count, NULL);
    free(raw);
    bool has_positive = false;
    for (size_t r = 0; prc == CLEFT_OK && r < rule_count; r++) {
        if (!rules[r].negated) {
            has_positive = true;
            break;
        }
    }
    if (prc != CLEFT_OK || !has_positive) {
        cleft_free_pattern_rules(rules, rule_count);
        free(b);
        return prc;
    }

    cleft_index idxs[2];
    bool idx_loaded[2] = {false, false};
    const char *idx_dirs[2] = {src_git_dir, dst_git_dir};
    memset(idxs, 0, sizeof(idxs));
    for (int ii = 0; ii < 2; ii++) {
        idx_loaded[ii] = idx_dirs[ii] != NULL && idx_dirs[ii][0] != '\0' &&
                         cleft_path_join(p, CLEFT_PATH_MAX, idx_dirs[ii], "index") == CLEFT_OK &&
                         cleft_index_read(p, alg, &idxs[ii]) == CLEFT_OK;
    }

    inc_walk_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.src_wt_real = src_wt_real;
    ctx.dst_wt = dst_wt;
    ctx.src_idx = idx_loaded[0] ? &idxs[0] : NULL;
    ctx.dst_idx = idx_loaded[1] ? &idxs[1] : NULL;
    ctx.rules = rules;
    ctx.rule_count = rule_count;

    int root_fd = open(src_wt_real, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd >= 0) {
        (void)walk_include_dir(&ctx, root_fd, "", false, -1, 0);
        close(root_fd);
    }

    if (ctx.stdin_buf.len > 0) {
        cleft_buf ci_out;
        cleft_buf_init(&ci_out);
        const char *ci_argv[] = {"check-ignore", "-z", "--stdin", NULL};
        int grc = cleft_run_git(src_wt_real, ci_argv, &ci_out, NULL, ctx.stdin_buf.data, ctx.stdin_buf.len);
        if (grc == 0 && ci_out.len > 0) {
            for (size_t pos = 0; pos < ci_out.len; ) {
                const char *key = ci_out.data + pos;
                size_t sl = strlen(key);
                pos += sl + 1;
                struct stat st;
                struct stat pst;
                if (sl == 0 ||
                    cleft_path_join(src_item, CLEFT_PATH_MAX, src_wt_real, key) != CLEFT_OK ||
                    lstat(src_item, &st) != 0 ||
                    cleft_path_join(dst_item, CLEFT_PATH_MAX, dst_wt, key) != CLEFT_OK ||
                    cleft_path_dirname(dst_item, p, CLEFT_PATH_MAX) != CLEFT_OK ||
                    cleft_mkdir_p(p, 0777) != CLEFT_OK ||
                    stat(p, &pst) != 0 || !S_ISDIR(pst.st_mode)) {
                    continue;
                }
                if (S_ISLNK(st.st_mode)) {
                    ssize_t tl = readlinkat(AT_FDCWD, src_item, p, CLEFT_PATH_MAX - 1);
                    if (tl > 0) {
                        p[tl] = '\0';
                        if (cleft_symlink_within_root(src_wt_real, key, p) && symlinkat(p, AT_FDCWD, dst_item) == 0) {
                            (*included_out)++;
                        }
                    }
                } else if (S_ISREG(st.st_mode) &&
                           cleft_cow_clone_file_simple(src_item, dst_item, st.st_mode & 0777u) == CLEFT_OK) {
                    (*included_out)++;
                }
            }
        }
        cleft_buf_free(&ci_out);
    }

    cleft_buf_free(&ctx.stdin_buf);
    for (int ii = 0; ii < 2; ii++) {
        if (idx_loaded[ii]) {
            cleft_index_free(&idxs[ii]);
        }
    }
    cleft_free_pattern_rules(rules, rule_count);
    free(b);
    return CLEFT_OK;
}
#define MAX_DONORS 16



static CLEFT_WT_NOINLINE void try_add_donor(
    cleft_donor_wt donors[MAX_DONORS],
    size_t *count,
    const char *root,
    const char *idx_dir,
    dev_t dest_dev,
    cleft_hash_alg alg,
    unsigned flags
) {
    if (*count >= MAX_DONORS) {
        return;
    }
    for (size_t k = 0; k < *count; k++) {
        if (strcmp(donors[k].root_dir, root) == 0) {
            return;
        }
    }
    struct stat st;
    if (stat(root, &st) != 0 || ((flags & 1u) != 0u && !S_ISDIR(st.st_mode)) || st.st_dev != dest_dev) {
        return;
    }
    cleft_donor_wt *d = &donors[*count];
    char idx_path[CLEFT_PATH_MAX];
    bool joined = cleft_path_join(idx_path, sizeof(idx_path), idx_dir, "index") == CLEFT_OK;
    bool loaded = joined && cleft_index_read(idx_path, alg, &d->index) == CLEFT_OK;
    if (loaded && (flags & 2u) != 0u && (d->index.has_unmerged || d->index.has_split_or_sparse || d->index.count == 0)) {
        cleft_index_free(&d->index);
        return;
    }
    if (!loaded && (flags & 4u) == 0u) {
        return;
    }
    cleft_copy_cstr(d->root_dir, sizeof(d->root_dir), root);
    if (joined) {
        cleft_copy_cstr(d->index_path, sizeof(d->index_path), idx_path);
        d->dev = st.st_dev;
    }
    d->loaded = loaded;
    (*count)++;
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
        try_add_donor(donors, &count, repo->top_level, repo->git_dir, dest_dev, alg, 4u);
    }

    char buf[CLEFT_PATH_MAX];
    struct stat dg_st;
    if (!cfg->is_bare &&
        cleft_path_dirname(repo->common_dir, buf, sizeof(buf)) == CLEFT_OK &&
        cleft_joined_stat(buf, ".git", &dg_st, false) && S_ISDIR(dg_st.st_mode)) {
        try_add_donor(donors, &count, buf, repo->common_dir, dest_dev, alg, 0u);
    }

    char wts_dir[CLEFT_PATH_MAX];
    DIR *d = cleft_opendir_joined(repo->common_dir, "worktrees", wts_dir, sizeof(wts_dir));
    if (d == NULL) {
        return count;
    }
    char wt_root[CLEFT_PATH_MAX];
    while (count < MAX_DONORS && cleft_readdir_joined(d, wts_dir, buf, CLEFT_PATH_MAX) != NULL) {
        if (!cleft_joined_stat(buf, "MERGE_HEAD", NULL, false) &&
            cleft_resolve_admin_wt_root(buf, 1u | 2u | 8u, wt_root, sizeof(wt_root))) {
            try_add_donor(donors, &count, wt_root, buf, dest_dev, alg, 1u | (repo->is_bare ? 2u : 0u));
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
    size_t len = cleft_path_trim_len(path);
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
        int n = suffix == 0
            ? snprintf(admin_dir_out, admin_sz, "%s/%s", wts_root, clean_base)
            : snprintf(admin_dir_out, admin_sz, "%s/%s%u", wts_root, clean_base, suffix);
        if (n < 0 || (size_t)n >= admin_sz) {
            admin_dir_out[0] = '\0';
            return CLEFT_ERR_FORMAT;
        }
        if (create) {
            if (mkdirat(AT_FDCWD, admin_dir_out, 0777) == 0) {
                return CLEFT_OK;
            }
            if (errno != EEXIST) {
                admin_dir_out[0] = '\0';
                return CLEFT_ERR_IO;
            }
        } else {
            struct stat st;
            if (lstat(admin_dir_out, &st) != 0) {
                return CLEFT_OK;
            }
        }
    }
    admin_dir_out[0] = '\0';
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
    const char *msg
) {
    char parent[CLEFT_PATH_MAX];
    if (cleft_path_dirname(log_file, parent, sizeof(parent)) != CLEFT_OK ||
        cleft_mkdir_p(parent, 0777) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }
    char ohex[CLEFT_OID_MAX_HEXSZ + 1];
    char nhex[CLEFT_OID_MAX_HEXSZ + 1];
    if (old_oid != NULL) {
        cleft_oid_to_hex(old_oid, ohex);
    } else {
        cleft_oid_zero_hex(alg, ohex);
    }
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

static CLEFT_WT_COLD int write_reflog_head(const char *admin_dir, cleft_hash_alg alg, const cleft_oid *commit_oid, char *buf) {
    if (cleft_path_join(buf, CLEFT_PATH_MAX, admin_dir, "logs/HEAD") != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    return append_reflog_entry(buf, alg, NULL, commit_oid, "reset: moving to HEAD");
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
    const char *argv[] = {"--git-dir", wt_git_dir, "--work-tree", dest_root, "checkout-index", "-f", "--stdin", "-z", NULL};
    int rc = cleft_run_git(dest_root, argv, NULL, NULL, stdin_paths.data, stdin_paths.len);
    cleft_buf_free(&stdin_paths);
    if (rc != 0) {
        return CLEFT_ERR_IO;
    }
    for (size_t i = 0; i < plan->count; i++) {
        cleft_target_entry *te = &plan->entries[i];
        if (te->action == CLEFT_ACT_ATTR_CHECKOUT &&
            cleft_joined_stat(dest_root, te->path, &te->out_stat, false)) {
            te->has_stat = true;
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
    cleft_json_append_kv(&j, "{\"ok\":true,\"backend\":", backend);
    cleft_json_append_kv(&j, ",\"path\":", dest_abs);
    cleft_json_append_kv(&j, ",\"commit\":", hex);
    cleft_json_append_kv(&j, ",\"branch\":", (detached || branch_name[0] == '\0') ? NULL : branch_name);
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
    cleft_json_append_kv(&j, ",\"fallback_reason\":", stats->fallback_reason[0] == '\0' ? NULL : stats->fallback_reason);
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
    cleft_flush_buf_stdout(&j);
}

static CLEFT_WT_COLD bool has_git_env_override(void) {
    for (size_t i = 0; i < 4; i++) {
        if (cleft_getenv_nonempty(k_git_env_vars[i]) != NULL) {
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



static CLEFT_WT_COLD int is_ambiguous_start_point(
    const char *git_dir,
    const char *common_dir,
    cleft_hash_alg alg,
    const char *spec
) {
    if (spec == NULL || spec[0] == '\0' ||
        strcmp(spec, "HEAD") == 0 || strcmp(spec, "@") == 0 ||
        strncmp(spec, "refs/", 5) == 0 ||
        strstr(spec, "@{") != NULL ||
        strstr(spec, "..") != NULL) {
        return 0;
    }
    cleft_oid oid;
    if (cleft_oid_from_hex(spec, strlen(spec), alg, &oid) == CLEFT_OK) {
        return 0;
    }
    return cleft_refs_is_ambiguous_name(git_dir, common_dir, alg, spec);
}

static CLEFT_WT_COLD bool has_dwim_remote_branch(const char *repo_cwd, const char *branch, const char *default_remote) {
    if (branch == NULL || branch[0] == '\0' || branch[0] == '/' || strncmp(branch, "refs/", 5) == 0) {
        return false;
    }
    cleft_buf out;
    cleft_buf_init(&out);
    const char *argv[] = {"for-each-ref", "--format=%(refname)", "refs/remotes", NULL};
    int matches = 0;
    bool default_matched = false;
    if (cleft_run_git_trimmed(repo_cwd, argv, false, &out)) {
        size_t blen = strlen(branch);
        size_t dlen = default_remote != NULL ? strlen(default_remote) : 0;
        size_t i = 0;
        const uint8_t *lp = NULL;
        size_t l = 0;
        while (cleft_next_line((const uint8_t *)out.data, out.len, &i, &lp, &l)) {
            const char *line = (const char *)lp;
            if (l <= 13 || memcmp(line, "refs/remotes/", 13) != 0) {
                continue;
            }
            const char *rest = line + 13;
            const char *slash = memchr(rest, '/', l - 13);
            if (slash != NULL && (size_t)((line + l) - (slash + 1)) == blen && memcmp(slash + 1, branch, blen) == 0) {
                matches++;
                if (dlen > 0 && (size_t)(slash - rest) == dlen && memcmp(rest, default_remote, dlen) == 0) {
                    default_matched = true;
                }
            }
        }
    }
    cleft_buf_free(&out);
    return matches == 1 || default_matched;
}

static CLEFT_WT_COLD void copy_worktree_config_filtered(const char *src_path, const char *dst_path) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(src_path, &raw, &len) != CLEFT_OK) {
        return;
    }
    int wrc = cleft_write_file_atomic(dst_path, raw, len, 0666);
    free(raw);
    if (wrc != CLEFT_OK) {
        return;
    }
    const char *unset_argv[] = {"config", "--file", dst_path, "--unset-all", "core.worktree", NULL};
    (void)cleft_run_git_capture(NULL, unset_argv, false, NULL);
    cleft_buf out;
    cleft_buf_init(&out);
    const char *get_bare[] = {"config", "--file", dst_path, "--type=bool", "--get", "core.bare", NULL};
    if (cleft_run_git_trimmed(NULL, get_bare, false, &out) && strncmp(out.data, "true", 4) == 0) {
        unset_argv[4] = "core.bare";
        (void)cleft_run_git_capture(NULL, unset_argv, false, NULL);
    }
    cleft_buf_free(&out);
}

static CLEFT_WT_NOINLINE void canonicalize_path_best(const char *path, char *out, size_t out_sz) {
    char cur[CLEFT_PATH_MAX];
    cleft_copy_cstr(cur, sizeof(cur), path);
    cur[cleft_path_trim_len(cur)] = '\0';
    if (cleft_path_realpath(cur, out, out_sz) == CLEFT_OK) {
        return;
    }
    char prefix[CLEFT_PATH_MAX];
    cleft_copy_cstr(prefix, sizeof(prefix), cur);
    for (;;) {
        if (!cleft_path_step_parent(prefix, sizeof(prefix))) {
            cleft_copy_cstr(out, out_sz, cur);
            return;
        }
        if (cleft_path_realpath(prefix, out, out_sz) == CLEFT_OK) {
            const char *rest = cur + strlen(prefix);
            while (*rest == '/') {
                rest++;
            }
            if (*rest != '\0' && cleft_path_join(out, out_sz, out, rest) != CLEFT_OK) {
                cleft_copy_cstr(out, out_sz, cur);
            }
            return;
        }
    }
}

static CLEFT_WT_COLD int check_existing_registered_worktree(
    const char *common_dir,
    const char *canon_dest,
    bool *is_locked_out
) {
    *is_locked_out = false;
    char wts_dir[CLEFT_PATH_MAX];
    DIR *d = cleft_opendir_joined(common_dir, "worktrees", wts_dir, sizeof(wts_dir));
    if (d == NULL) {
        return CLEFT_OK;
    }
    char admin[CLEFT_PATH_MAX];
    char wt_root[CLEFT_PATH_MAX];
    int rc = CLEFT_OK;
    while (cleft_readdir_joined(d, wts_dir, admin, sizeof(admin)) != NULL) {
        if (cleft_resolve_admin_wt_root(admin, 0u, wt_root, sizeof(wt_root))) {
            canonicalize_path_best(wt_root, wt_root, sizeof(wt_root));
            if (strcmp(wt_root, canon_dest) == 0) {
                if (cleft_joined_stat(admin, "locked", NULL, false)) {
                    *is_locked_out = true;
                }
                rc = CLEFT_ERR_EXISTS;
                break;
            }
        }
    }
    closedir(d);
    return rc;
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
        (void)poll(NULL, 0, 2);
    }
    return CLEFT_ERR_IO;
}

static CLEFT_WT_NOINLINE int find_existing_ancestor_dir(const char *path, char *out, size_t out_sz, struct stat *st_out) {
    size_t len = strlen(path);
    if (len + 1 > out_sz) {
        return CLEFT_ERR_FORMAT;
    }
    memmove(out, path, len + 1);
    for (;;) {
        if (stat(out, st_out) == 0) {
            return S_ISDIR(st_out->st_mode) ? CLEFT_OK : CLEFT_ERR_IO;
        }
        if (!cleft_path_step_parent(out, out_sz)) {
            return CLEFT_ERR_NOTFOUND;
        }
    }
}

static CLEFT_WT_NOINLINE bool run_git_clean_line(const char *cwd, const char *const *argv, cleft_buf *out) {
    for (size_t i = 0; i < 4; i++) {
        unsetenv(k_git_env_vars[i]);
    }
    return cleft_run_git_trimmed(cwd, argv, false, out);
}

static CLEFT_WT_COLD __attribute__((noinline)) void emit_json_error(const char *backend, int exit_code, const char *reason, const char *err) {
    cleft_buf j;
    cleft_buf_init(&j);
    (void)cleft_buf_appendf(&j, "{\"ok\":false,\"backend\":\"%s\",\"exit_code\":%d", backend, exit_code);
    cleft_json_append_kv(&j, ",\"fallback_reason\":", reason);
    cleft_json_append_kv(&j, ",\"error\":", err != NULL ? err : "");
    (void)cleft_buf_append_str(&j, "}\n");
    cleft_flush_buf_stdout(&j);
}

CLEFT_WT_NOINLINE int cleft_refuse_require_cow(bool json_out, const char *reason) {
    char msg[320];
    snprintf(msg, sizeof(msg), "--require-cow: refusing fallback to git worktree add (%s)", reason);
    if (json_out) {
        emit_json_error("cleft", 128, reason, msg);
        return 128;
    }
    return fatal_err("%s", msg);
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
    static const char *const k_strip1[2] = {"--verify", "--index-version"};
    for (int i = 1; i < opts->orig_argc; i++) {
        const char *a = opts->orig_argv[i];
        if (cleft_str_index(a, k_strip0, 4, false) >= 0) {
            continue;
        }
        bool skip = false;
        for (int s = 0; s < 2; s++) {
            size_t sl = strlen(k_strip1[s]);
            if (strncmp(a, k_strip1[s], sl) == 0 && (a[sl] == '\0' || a[sl] == '=')) {
                if (a[sl] == '\0') {
                    i++;
                }
                skip = true;
                break;
            }
        }
        if (!skip) {
            argv[k++] = a;
        }
    }
    argv[k] = NULL;
    if (!opts->json_output) {
        execvp("git", (char *const *)argv);
        fprintf(stderr, "execvp git: %s\n", strerror(errno));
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
    const char *rev_argv[] = {"rev-parse", "--verify", "-q", "HEAD", NULL};
    if (run_git_clean_line(dest_abs, rev_argv, &out_b)) {
        size_t hlen = strlen(out_b.data);
        cleft_hash_alg alg = hlen == CLEFT_OID_MAX_HEXSZ ? CLEFT_HASH_SHA256 : CLEFT_HASH_SHA1;
        if (cleft_oid_from_hex(out_b.data, hlen, alg, &head_oid) != CLEFT_OK) {
            head_oid.len = (uint8_t)cleft_oid_rawsz(alg);
        }
    }
    const char *sym_argv[] = {"symbolic-ref", "--short", "-q", "HEAD", NULL};
    bool is_detached = !run_git_clean_line(dest_abs, sym_argv, &out_b);
    emit_json_result(dest_abs, &head_oid, is_detached ? "" : out_b.data, is_detached, &st, "git");
    cleft_buf_free(&out_b);
    return 0;
}

static bool is_prev_branch_syntax(const char *s) {
    return s != NULL && (strcmp(s, "-") == 0 || strstr(s, "@{") != NULL);
}

static CLEFT_WT_COLD const char *preflight_delegate_reason(const cleft_add_opts *opts) {
    if (has_git_env_override()) {
        return "git_env_override";
    }
    if (cleft_getenv_nonempty("GIT_ATTR_SOURCE") != NULL) {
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
    int n = snprintf(out, out_sz, "%s/logs/%s", common_dir, target_full_ref);
    return n > 0 && (size_t)n < out_sz;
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
    for (size_t pi = 0; pi < plan->count; pi++) {
        const cleft_target_entry *pe = &plan->entries[pi];
        if ((pe->mode & 0111u) == 0 && !S_ISLNK(pe->mode)) {
            continue;
        }
        const char *tail = is_dot ? pe->path
            : (pe->path_len > hlen && memcmp(pe->path, hp, hlen) == 0 && pe->path[hlen] == '/'
                ? pe->path + hlen + 1 : NULL);
        if (tail != NULL && cleft_str_index(tail, names, 2, false) >= 0) {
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
    int grc = cleft_run_git_capture(repo_cwd, reg_argv, false, NULL);
    if (grc != 0) {
        rs->fail_exit_code = grc;
        return CLEFT_ERR_GENERIC;
    }
    rs->dest_created = true;
    if (create_new_branch && !overwrite_branch) {
        rs->branch_created = true;
    }
    if (read_dotgit_gitdir(dest_abs, rs->admin_dir, sizeof(rs->admin_dir)) <= 0 ||
        cleft_path_realpath(rs->admin_dir, rs->admin_dir, sizeof(rs->admin_dir)) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }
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
    wt_reg_state *rs,
    char *p1,
    char *p2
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
        mkdirat(AT_FDCWD, dest_abs, 0777) != 0) {
        return CLEFT_ERR_IO;
    }
    rs->dest_created = true;

    if (write_joined_fmt(rs->admin_dir, "gitdir", "%s/.git\n", dest_abs) != CLEFT_OK ||
        write_joined_file(rs->admin_dir, "commondir", "../..\n", 6) != CLEFT_OK ||
        write_joined_fmt(dest_abs, ".git", "gitdir: %s\n", rs->admin_dir) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }

    if (create_new_branch) {
        cleft_oid old_branch_oid;
        bool had_old_branch = overwrite_branch &&
            cleft_refs_resolve_ref(repo->git_dir, repo->common_dir, cfg->hash_alg, target_full_ref, &old_branch_oid) == CLEFT_OK;
        char *full_log = p1;
        bool need_log = false;
        if (join_branch_reflog_path(repo->common_dir, target_full_ref, full_log, CLEFT_PATH_MAX)) {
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
            if (append_reflog_entry(full_log, cfg->hash_alg, had_old_branch ? &old_branch_oid : NULL, target_commit, rmsg) != CLEFT_OK) {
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
        (void)write_reflog_head(rs->admin_dir, cfg->hash_alg, target_commit, p1);
    }

    if (cfg->worktree_config &&
        cleft_path_join(p1, CLEFT_PATH_MAX, repo->git_dir, "config.worktree") == CLEFT_OK &&
        cleft_path_join(p2, CLEFT_PATH_MAX, rs->admin_dir, "config.worktree") == CLEFT_OK) {
        copy_worktree_config_filtered(p1, p2);
    }
    if (cfg->sparse_checkout) {
        uint8_t *sc_raw = NULL;
        size_t sc_len = 0;
        if (cleft_read_joined_file(repo->git_dir, "info/sparse-checkout", &sc_raw, &sc_len) != CLEFT_OK) {
            (void)cleft_read_joined_file(repo->common_dir, "info/sparse-checkout", &sc_raw, &sc_len);
        }
        if (sc_raw != NULL) {
            if (cleft_path_join(p1, CLEFT_PATH_MAX, rs->admin_dir, "info") == CLEFT_OK &&
                cleft_mkdir_p(p1, 0777) == CLEFT_OK) {
                (void)write_joined_file(p1, "sparse-checkout", sc_raw, sc_len);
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
    const char *rslash = strncmp(up_ref, "refs/remotes/", 13) == 0 ? strchr(up_ref + 13, '/') : NULL;
    bool is_remote = rslash != NULL && cleft_lines_contain(
        src_extra->configured_remotes,
        src_extra->configured_remotes_len,
        up_ref + 13,
        (size_t)(rslash - (up_ref + 13))
    );
    cleft_auto_setup_merge m = src_extra->auto_setup_merge;
    bool ok = (m == CLEFT_ASM_TRUE && is_remote) ||
              (m == CLEFT_ASM_ALWAYS && (is_remote || strncmp(up_ref, "refs/heads/", 11) == 0)) ||
              (m == CLEFT_ASM_SIMPLE && is_remote && strcmp(rslash + 1, target_short_branch) == 0);
    return ok ? up_ref : NULL;
}

static CLEFT_WT_COLD int run_set_upstream(
    const char *repo_cwd,
    const char *up_ref,
    const char *target_short_branch
) {
    const char *up_argv[] = {"branch", "-q", "--set-upstream-to", up_ref, target_short_branch, NULL};
    return cleft_run_git_capture(repo_cwd, up_argv, false, NULL);
}

static CLEFT_WT_COLD void finalize_worktree_lock(const char *admin_dir, const cleft_add_opts *opts) {
    if (!opts->lock) {
        (void)cleft_joined_unlink(admin_dir, "locked");
        return;
    }
    if (opts->lock_reason == NULL || opts->lock_reason[0] == '\0') {
        (void)write_joined_file(admin_dir, "locked", "", 0);
    } else {
        (void)write_joined_fmt(admin_dir, "locked", "%s\n", opts->lock_reason);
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
        hex[7] = '\0';
        char subj[256];
        extract_commit_subject(odb, target_commit, subj, sizeof(subj));
        fprintf(
            stderr,
            "Preparing worktree (%s%s%s)\nHEAD is now at %s %s\n",
            detach ? "detached HEAD " : (create_new_branch ? "new branch '" : "checking out '"),
            detach ? hex : target_short_branch,
            detach ? "" : "'",
            hex,
            subj
        );
    }
}

typedef struct {
    cleft_stats stats;
    cleft_odb odb;
    cleft_plan plan;
    cleft_cow_probe_result probe;
    cleft_oid head_commit;
    cleft_oid head_tree;
    cleft_oid target_commit;
    cleft_oid target_tree;
    wt_reg_state rs;
    cleft_repo repo;
    cleft_config src_cfg;
    cleft_config cfg;
    cleft_config_extra src_extra;
    cleft_config_extra cfg_extra;
    char source_head_branch[CLEFT_PATH_MAX];
    char source_head_full_ref[CLEFT_PATH_MAX];
    char dest_abs[CLEFT_PATH_MAX];
    char dest_parent[CLEFT_PATH_MAX];
    char target_full_ref[CLEFT_PATH_MAX];
    char target_short_branch[CLEFT_PATH_MAX];
    char resolved_branch_ref[CLEFT_PATH_MAX];
    char planned_admin[CLEFT_PATH_MAX];
    char scratch[CLEFT_PATH_MAX];
    char scratch2[CLEFT_PATH_MAX];
    cleft_donor_wt donors[MAX_DONORS];
} add_ctx;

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
        return delegate_git_worktree_add(opts, del_reason, t_start);
    }

    add_ctx *a = calloc(1, sizeof(*a));
    if (a == NULL) {
        return 1;
    }
    int ret = 128;
    size_t donor_count = 0;
    bool odb_open = false;
    bool plan_built = false;

    if (cleft_repo_discover(NULL, &a->repo) != CLEFT_OK) {
        ret = fatal_err("not a git repository (or any of the parent directories): .git");
        goto out;
    }

    const char *repo_cwd = a->repo.is_bare ? a->repo.git_dir : a->repo.top_level;

    (void)cleft_read_head_symref(
        a->repo.git_dir,
        a->source_head_branch,
        sizeof(a->source_head_branch),
        a->source_head_full_ref,
        sizeof(a->source_head_full_ref)
    );

    (void)cleft_config_load_ex(
        a->repo.git_dir,
        a->repo.common_dir,
        repo_cwd,
        a->source_head_branch[0] != '\0' ? a->source_head_branch : NULL,
        &a->src_cfg,
        &a->src_extra
    );
    del_reason = config_delegate_reason(&a->src_cfg, &a->src_extra, a->repo.common_dir, repo_cwd, false);
    if (del_reason != NULL) {
        goto do_delegate;
    }
    a->cfg = a->src_cfg;
    a->cfg_extra = a->src_extra;

    if (cleft_path_make_abs(opts->dest_path, a->dest_abs, sizeof(a->dest_abs)) != CLEFT_OK) {
        ret = fatal_err("invalid destination path");
        goto out;
    }

    struct stat dst_st;
    if (lstat(a->dest_abs, &dst_st) == 0) {
        del_reason = "existing_destination";
        goto do_delegate;
    }

    canonicalize_path_best(a->dest_abs, a->scratch, sizeof(a->scratch));
    bool reg_locked = false;
    if (check_existing_registered_worktree(a->repo.common_dir, a->scratch, &reg_locked) != CLEFT_OK) {
        if (opts->force < (reg_locked ? 2 : 1)) {
            ret = fatal_err(
                "'%s' is a missing but %s worktree;\nuse 'add %s' to override, or %s'prune' or 'remove' to clear",
                opts->dest_path,
                reg_locked ? "locked" : "already registered",
                reg_locked ? "-f -f" : "-f",
                reg_locked ? "'unlock' and " : ""
            );
            goto out;
        }
        del_reason = "missing_registered_worktree";
        goto do_delegate;
    }

    if (cleft_path_dirname(a->dest_abs, a->dest_parent, sizeof(a->dest_parent)) != CLEFT_OK) {
        ret = fatal_err("invalid destination parent");
        goto out;
    }

    struct stat dest_parent_st;
    if (find_existing_ancestor_dir(a->dest_parent, a->scratch, sizeof(a->scratch), &dest_parent_st) != CLEFT_OK) {
        del_reason = "dest_parent_stat";
        goto do_delegate;
    }

    donor_count = load_donors(&a->repo, &a->cfg, dest_parent_st.st_dev, a->cfg.hash_alg, a->donors);
    if (a->repo.is_bare && donor_count == 0) {
        del_reason = "bare_repo_no_donor";
        goto do_delegate;
    }

    const char *probe_donor_dir = donor_count > 0 ? a->donors[0].root_dir : repo_cwd;
#if defined(__APPLE__)
    if (!cleft_cow_probe_fast(probe_donor_dir, a->scratch, &a->probe)) {
        (void)cleft_cow_probe(probe_donor_dir, a->scratch, &a->probe);
    }
#else
    (void)cleft_cow_probe(probe_donor_dir, a->scratch, &a->probe);
#endif
    const char *allow_copy = getenv("CLEFT_ALLOW_COPY_FALLBACK");
    if (!a->probe.supported && (opts->require_cow || !(allow_copy != NULL && strcmp(allow_copy, "1") == 0))) {
        del_reason = a->probe.detail[0] != '\0' ? a->probe.detail : "cow_unsupported";
        goto do_delegate;
    }

    bool relative = opts->relative_paths_explicit ? opts->relative_paths_value : a->cfg.relative_worktrees;
    bool delegate_reg = relative;

    double t_after_preflight = cleft_now_ms();
    a->stats.ms_preflight = t_after_preflight - t_start;

    if (cleft_odb_open(&a->odb, a->repo.common_dir, a->cfg.hash_alg) != CLEFT_OK) {
        del_reason = "odb_open_failed";
        goto do_delegate;
    }
    odb_open = true;

    if (a->odb.has_promisor_pack) {
        del_reason = "promisor_repo";
        goto do_delegate;
    }

    bool have_head = false;
    if (cleft_refs_read_head(a->repo.git_dir, a->repo.common_dir, a->cfg.hash_alg, &a->head_commit, NULL, 0) == CLEFT_OK &&
        cleft_refs_commit_tree(&a->odb, &a->head_commit, &a->head_tree, NULL, NULL) == CLEFT_OK) {
        have_head = true;
    }

    bool detach = opts->detach;
    bool create_new_branch = false;
    bool overwrite_branch = false;
    const char *spec = opts->commit_ish != NULL ? opts->commit_ish : "HEAD";

    if (!have_head && !detach && opts->commit_ish == NULL) {
        del_reason = "unborn_head";
        goto do_delegate;
    }

    const char *branch_src = NULL;
    if (opts->new_branch != NULL) {
        detach = false;
        create_new_branch = true;
        overwrite_branch = opts->force_branch;
        branch_src = opts->new_branch;
    } else if (!detach && opts->commit_ish == NULL) {
        branch_src = path_basename_ptr(a->dest_abs);
    } else if (!detach && opts->commit_ish != NULL &&
               strncmp(opts->commit_ish, "refs/", 5) != 0 &&
               cleft_refs_branch_exists(a->repo.common_dir, opts->commit_ish)) {
        branch_src = opts->commit_ish;
    }
    if (branch_src != NULL) {
        cleft_copy_cstr(a->target_short_branch, sizeof(a->target_short_branch), branch_src);
        snprintf(a->target_full_ref, sizeof(a->target_full_ref), "refs/heads/%s", branch_src);
        if (opts->new_branch == NULL) {
            if (opts->commit_ish != NULL || cleft_refs_branch_exists(a->repo.common_dir, a->target_full_ref)) {
                create_new_branch = false;
                spec = a->target_full_ref;
            } else if (a->src_extra.guess_remote) {
                del_reason = "guess_remote";
                goto do_delegate;
            } else {
                create_new_branch = true;
                spec = "HEAD";
            }
        }
    }

    if (create_new_branch && !cleft_refs_is_valid_branch_name(a->target_short_branch)) {
        ret = fatal_err("'%s' is not a valid branch name", a->target_short_branch);
        goto out;
    }
    if (opts->new_branch != NULL && opts->commit_ish != NULL) {
        int amb = is_ambiguous_start_point(a->repo.git_dir, a->repo.common_dir, a->cfg.hash_alg, opts->commit_ish);
        if (amb > 0) {
            (void)fatal_err("ambiguous object name: '%s'", opts->commit_ish);
            ret = 255;
            goto out;
        }
        if (amb < 0) {
            del_reason = "ref_fallback";
            goto do_delegate;
        }
    }

    if (cleft_refs_resolve_commitish(
            a->repo.git_dir,
            a->repo.common_dir,
            repo_cwd,
            &a->odb,
            spec,
            &a->target_commit,
            &a->target_tree,
            a->resolved_branch_ref,
            sizeof(a->resolved_branch_ref)) != CLEFT_OK) {
        if (opts->new_branch == NULL && !detach && opts->commit_ish != NULL &&
            (a->src_extra.has_custom_fetch ||
             has_dwim_remote_branch(repo_cwd, opts->commit_ish, a->src_extra.default_remote))) {
            del_reason = "guess_remote";
            goto do_delegate;
        }
        ret = fatal_err("invalid reference: %s", spec);
        goto out;
    }

    if (opts->new_branch == NULL && !detach && opts->commit_ish != NULL && a->target_full_ref[0] == '\0') {
        if (strncmp(a->resolved_branch_ref, "refs/heads/", 11) == 0 &&
            strcmp(a->resolved_branch_ref + 11, opts->commit_ish) == 0) {
            cleft_copy_cstr(a->target_full_ref, sizeof(a->target_full_ref), a->resolved_branch_ref);
            cleft_copy_cstr(a->target_short_branch, sizeof(a->target_short_branch), a->resolved_branch_ref + 11);
        } else {
            detach = true;
        }
    }

    const char *up_ref = NULL;
    if (create_new_branch && !(opts->track_explicit && !opts->track_value)) {
        if (a->src_extra.auto_setup_merge == CLEFT_ASM_INHERIT) {
            del_reason = "auto_setup_merge_inherit";
            goto do_delegate;
        }
        if (a->src_extra.has_custom_fetch && a->src_extra.auto_setup_merge != CLEFT_ASM_FALSE) {
            del_reason = "custom_fetch_tracking";
            goto do_delegate;
        }
        up_ref = upstream_ref_for_new_branch(opts, &a->src_extra, a->resolved_branch_ref, a->source_head_full_ref, a->target_short_branch);
        if (up_ref != NULL && cleft_joined_stat(a->repo.common_dir, "config.lock", NULL, false)) {
            del_reason = "config_locked";
            goto do_delegate;
        }
    }

    if (a->src_extra.has_onbranch_include || a->src_extra.has_gitdir_include) {
        const char *match_gd = a->repo.git_dir;
        if (find_or_create_admin_dir(a->repo.common_dir, path_basename_ptr(a->dest_abs), false, a->planned_admin, sizeof(a->planned_admin)) == CLEFT_OK) {
            match_gd = a->planned_admin;
        }
        (void)cleft_config_load_target(
            a->repo.git_dir,
            match_gd,
            a->repo.common_dir,
            repo_cwd,
            (!detach && a->target_short_branch[0] != '\0') ? a->target_short_branch : NULL,
            &a->cfg,
            &a->cfg_extra
        );
        del_reason = config_delegate_reason(&a->cfg, &a->cfg_extra, a->repo.common_dir, repo_cwd, true);
        if (del_reason != NULL) {
            goto do_delegate;
        }
    }

    if (!detach && a->target_full_ref[0] != '\0') {
        int brc = check_target_branch_available(
            &a->repo, &a->cfg, opts, a->target_full_ref, a->target_short_branch, create_new_branch, overwrite_branch, true
        );
        if (brc == CLEFT_ERR_FALLBACK) {
            del_reason = "symref_branch";
            goto do_delegate;
        }
        if (brc != CLEFT_OK) {
            goto out;
        }
    }

    int rc = cleft_plan_build(
        &a->cfg,
        &a->odb,
        a->repo.common_dir,
        a->repo.git_dir,
        repo_cwd,
        have_head ? &a->head_tree : NULL,
        &a->target_commit,
        &a->target_tree,
        a->donors,
        donor_count,
        &a->plan
    );
    if (rc != CLEFT_OK) {
        del_reason = "plan_build_fallback";
        goto do_delegate;
    }
    plan_built = true;

    if (target_tree_has_delegated_hook(&a->cfg, &a->plan)) {
        del_reason = "target_tree_hook";
        goto do_delegate;
    }

    if (cleft_mkdir_p(a->dest_parent, 0777) != CLEFT_OK) {
        ret = fatal_err("could not create parent directory '%s'", a->dest_parent);
        goto out;
    }

    if (cleft_path_realpath(a->dest_parent, a->dest_parent, sizeof(a->dest_parent)) == CLEFT_OK &&
        cleft_path_join(a->scratch, sizeof(a->scratch), a->dest_parent, path_basename_ptr(a->dest_abs)) == CLEFT_OK) {
        cleft_copy_cstr(a->dest_abs, sizeof(a->dest_abs), a->scratch);
    }

    double t_after_plan = cleft_now_ms();
    a->stats.ms_plan = t_after_plan - t_after_preflight;

    struct sigaction old_sa[3];
    set_cancel_signals(true, old_sa);

    a->rs.cleanup_del_reason = "materialize_fallback";
    bool check_admin_change = a->src_extra.has_gitdir_include || a->cfg_extra.has_gitdir_include;

    if (delegate_reg) {
        rc = register_worktree_git(
            &a->repo, &a->cfg, opts, repo_cwd, a->dest_abs, a->planned_admin, check_admin_change,
            relative, detach, create_new_branch, overwrite_branch,
            a->target_full_ref, a->target_short_branch, &a->target_commit, &a->rs
        );
    } else {
        rc = register_worktree_native(
            &a->repo, &a->cfg, &a->cfg_extra, opts, a->dest_abs, a->planned_admin, check_admin_change,
            detach, create_new_branch, overwrite_branch,
            a->target_full_ref, a->target_short_branch, &a->target_commit, &a->rs, a->scratch, a->scratch2
        );
    }
    if (rc != CLEFT_OK) {
        goto cleanup_fail;
    }

    {
        char oh[CLEFT_OID_MAX_HEXSZ + 1];
        cleft_oid_to_hex(&a->target_commit, oh);
        (void)write_joined_fmt(a->rs.admin_dir, "ORIG_HEAD", "%s\n", oh);
    }

    if (up_ref != NULL) {
        int uprc = run_set_upstream(repo_cwd, up_ref, a->target_short_branch);
        if (uprc != 0) {
            a->rs.fail_exit_code = uprc > 0 ? uprc : 128;
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
        }
    }

    double t_after_reg = cleft_now_ms();
    a->stats.ms_register = t_after_reg - t_after_plan;

    rc = cleft_cow_materialize(
        &a->cfg,
        opts,
        &a->odb,
        a->donors,
        donor_count,
        a->dest_abs,
        &a->plan,
        &a->stats,
        &g_cleft_cancel
    );
    if (rc != CLEFT_OK || g_cleft_cancel != 0) {
        goto cleanup_fail;
    }

    double t_after_mat = cleft_now_ms();
    a->stats.ms_materialize = t_after_mat - t_after_reg;

    int index_ver = opts->index_version_override != 0
        ? opts->index_version_override
        : (a->cfg.index_version_explicit ? a->cfg.index_version : 4);

    if (cleft_path_join(a->scratch, sizeof(a->scratch), a->rs.admin_dir, "index") != CLEFT_OK) {
        rc = CLEFT_ERR_FORMAT;
        goto cleanup_fail;
    }

    if (write_plan_index(a->scratch, index_ver, a->cfg.hash_alg, &a->plan) != CLEFT_OK) {
        rc = CLEFT_ERR_IO;
        goto cleanup_fail;
    }

    if (a->plan.attr_checkout_count > 0) {
        if (run_attr_checkout_hybrid(a->rs.admin_dir, a->dest_abs, &a->plan) != CLEFT_OK ||
            write_plan_index(a->scratch, index_ver, a->cfg.hash_alg, &a->plan) != CLEFT_OK) {
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
        }
    }

    if (branch_moved_since(&a->repo, a->cfg.hash_alg, detach, create_new_branch, a->target_full_ref, &a->target_commit)) {
        a->rs.cleanup_del_reason = "branch_moved_concurrently";
        rc = CLEFT_ERR_FALLBACK;
        goto cleanup_fail;
    }

    double t_after_idx = cleft_now_ms();
    a->stats.ms_index = t_after_idx - t_after_mat;

    if (!delegate_reg) {
        finalize_worktree_lock(a->rs.admin_dir, opts);
    }

    bool do_include = opts->include_explicit ? opts->include_ignored : a->cfg.auto_include;
    if (do_include && !a->repo.is_bare && a->repo.top_level[0] != '\0') {
        (void)apply_include_file(a->repo.top_level, a->repo.git_dir, a->dest_abs, a->rs.admin_dir, a->cfg.hash_alg, &a->stats.included_entries);
    }

    int hook_rc = 0;
    if (hook_exists_exec(&a->src_cfg, a->repo.common_dir, repo_cwd, "post-checkout", a->scratch, sizeof(a->scratch))) {
        hook_rc = run_post_checkout_hook(a->scratch, a->dest_abs, a->cfg.hash_alg, &a->target_commit, opts->json_output);
    }

    set_cancel_signals(false, old_sa);
    a->stats.ms_total = cleft_now_ms() - t_start;
    emit_add_summary(&a->odb, opts, a->dest_abs, &a->target_commit, a->target_short_branch, detach, create_new_branch, &a->stats, hook_rc);
    ret = hook_rc;
    goto out;

cleanup_fail:
    if (a->rs.wt_lock_held) {
        (void)unlink(a->rs.wt_lock_path);
    }
    if (a->rs.dest_created) {
        (void)cleft_rm_rf(a->dest_abs);
    }
    if (a->rs.admin_created && a->rs.admin_dir[0] != '\0') {
        (void)cleft_rm_rf(a->rs.admin_dir);
    }
    if (a->rs.branch_created && a->target_full_ref[0] != '\0') {
        (void)cleft_refs_delete_branch(a->repo.common_dir, a->target_full_ref);
        if (join_branch_reflog_path(a->repo.common_dir, a->target_full_ref, a->scratch, sizeof(a->scratch))) {
            (void)unlink(a->scratch);
        }
    }
    set_cancel_signals(false, old_sa);

    int sig_caught = (int)g_cleft_cancel;
    if (sig_caught != 0) {
        raise(sig_caught);
        ret = 128 + sig_caught;
        goto out;
    }
    if (a->rs.fail_exit_code != 0) {
        ret = a->rs.fail_exit_code;
        goto out;
    }
    if (rc == CLEFT_ERR_NOTFOUND || rc == CLEFT_ERR_FORMAT) {
        ret = fatal_err("failed to materialize worktree");
        goto out;
    }
    del_reason = a->rs.cleanup_del_reason;

do_delegate:
out:
    if (plan_built) {
        cleft_plan_free(&a->plan);
    }
    free_donors(a->donors, donor_count);
    if (odb_open) {
        cleft_odb_close(&a->odb);
    }
    if (del_reason != NULL) {
        ret = delegate_git_worktree_add(opts, del_reason, t_start);
    }
    free(a);
    return ret;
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
    const char *dest_git_dir =
        (cleft_repo_discover(dest_abs, &dest_repo) == CLEFT_OK && !dest_repo.is_bare)
            ? dest_repo.git_dir : NULL;
    uint64_t count = 0;
    (void)apply_include_file(repo.top_level, repo.git_dir, dest_abs, dest_git_dir, cfg.hash_alg, &count);
    if (json_output) {
        cleft_buf j;
        cleft_buf_init(&j);
        cleft_json_append_kv(&j, "{\"ok\":true,\"path\":", dest_abs);
        (void)cleft_buf_appendf(&j, ",\"included_entries\":%llu}\n", (unsigned long long)count);
        cleft_flush_buf_stdout(&j);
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
        cleft_json_append_kv(&j, ",\"filesystem\":", probe.fs_type);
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
        cleft_json_append_kv(&j, ",\"detail\":", probe.detail);
        (void)cleft_buf_append_str(&j, "}\n");
        cleft_flush_buf_stdout(&j);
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
