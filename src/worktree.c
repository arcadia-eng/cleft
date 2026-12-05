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

static const char *const k_tf[2] = {"false", "true"};

static CLEFT_WT_NOINLINE void unset_git_env(void) {
    for (size_t i = 0; i < 4; i++) {
        unsetenv(k_git_env_vars[i]);
    }
}

static void cleft_sig_handler(int sig) {
    g_cleft_cancel = sig;
}

static CLEFT_WT_NOINLINE __attribute__((format(printf, 1, 2))) int fatal_err(const char *fmt, ...) {
    cleft_buf b;
    cleft_buf_init(&b);
    va_list ap;
    va_start(ap, fmt);
    (void)cleft_buf_vappendf(&b, fmt, ap);
    va_end(ap);
    fprintf(stderr, "fatal: %s\n", b.data != NULL ? b.data : "");
    cleft_buf_free(&b);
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

static CLEFT_WT_COLD size_t ceiling_prefix_len(const char *cur, char *ent) {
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
            memcpy(ent, p, elen);
            ent[elen] = '\0';
            ent[cleft_path_trim_len(ent)] = '\0';
            if (resolve_symlinks) {
                (void)cleft_path_realpath(ent, ent, CLEFT_PATH_MAX);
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
    char *cur = repo->git_dir;
    char *dotgit = repo->common_dir;
    if (start_dir != NULL && start_dir[0] != '\0') {
        if (cleft_path_realpath(start_dir, cur, CLEFT_PATH_MAX) != CLEFT_OK) {
            return CLEFT_ERR_NOTFOUND;
        }
    } else if (getcwd(cur, CLEFT_PATH_MAX) == NULL) {
        return CLEFT_ERR_IO;
    }
    size_t ceil_len = ceiling_prefix_len(cur, dotgit);
    const char *across_env = cleft_getenv_nonempty("GIT_DISCOVERY_ACROSS_FILESYSTEM");
    bool across_fs = across_env != NULL && cleft_config_parse_bool(across_env, false);
    struct stat cur_st;
    bool have_dev = !across_fs && stat(cur, &cur_st) == 0;
    dev_t start_dev = have_dev ? cur_st.st_dev : 0;

    for (;;) {
        const char *found_gd = NULL;
        if (cleft_path_join(dotgit, CLEFT_PATH_MAX, cur, ".git") == CLEFT_OK) {
            struct stat st;
            if (stat(dotgit, &st) == 0) {
                if (S_ISDIR(st.st_mode) && is_git_dir(dotgit)) {
                    found_gd = dotgit;
                } else if (S_ISREG(st.st_mode)) {
                    int gr = read_dotgit_gitdir(cur, dotgit, CLEFT_PATH_MAX);
                    if (gr < 0) {
                        return CLEFT_ERR_FORMAT;
                    }
                    if (gr > 0) {
                        found_gd = dotgit;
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
        if (!cleft_path_step_parent(cur, CLEFT_PATH_MAX) ||
            (ceil_len > 0 && strlen(cur) <= ceil_len) ||
            (have_dev && (stat(cur, &cur_st) != 0 || cur_st.st_dev != start_dev))) {
            break;
        }
    }
    repo->git_dir[0] = '\0';
    repo->common_dir[0] = '\0';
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
    const char *new_hex,
    bool redirect_stdout_to_stderr
) {
    char zero_hex[CLEFT_OID_MAX_HEXSZ + 1];
    cleft_oid_zero_hex(alg, zero_hex);

    pid_t pid = fork();
    if (pid < 0) {
        return 127;
    }
    if (pid == 0) {
        if (chdir(dest_root) != 0) {
            _exit(127);
        }
        unset_git_env();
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
        sh_argv[3] = (char *)new_hex;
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
    char *rel_buf;
    char *ltgt_buf;
    cleft_buf stdin_buf;
} inc_walk_ctx;

static CLEFT_WT_NOINLINE bool read_safe_symlink(
    int dir_fd,
    const char *path,
    const char *root_real,
    const char *rel,
    char *out,
    size_t out_sz
) {
    ssize_t tl = readlinkat(dir_fd, path, out, out_sz - 1);
    if (tl <= 0) {
        return false;
    }
    out[tl] = '\0';
    return cleft_symlink_within_root(root_real, rel, out);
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

static CLEFT_WT_COLD bool any_rule_can_descend(const cleft_pattern_rule *rules, size_t rule_count, const char *dir_rel, int min_rule_idx) {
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
    size_t base_len,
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
    while ((ent = readdir(d)) != NULL) {
        if (cleft_is_dot_dir(ent->d_name) || strcmp(ent->d_name, ".git") == 0) {
            continue;
        }
        size_t nlen = strlen(ent->d_name);
        size_t rel_len = base_len + (base_len > 0 ? 1 : 0) + nlen;
        if (rel_len >= CLEFT_PATH_MAX) {
            continue;
        }
        if (base_len > 0) {
            ctx->rel_buf[base_len] = '/';
            memcpy(ctx->rel_buf + base_len + 1, ent->d_name, nlen + 1);
        } else {
            memcpy(ctx->rel_buf, ent->d_name, nlen + 1);
        }
        const char *rel = ctx->rel_buf;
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
                    rc = walk_include_dir(ctx, sub_fd, rel_len, child_inc, child_ridx, depth + 1);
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
        if (S_ISLNK(st.st_mode) && !read_safe_symlink(dir_fd, ent->d_name, ctx->src_wt_real, rel, ctx->ltgt_buf, CLEFT_PATH_MAX)) {
            continue;
        }
        rc = cleft_buf_append(&ctx->stdin_buf, rel, rel_len + 1);
        if (rc != CLEFT_OK) {
            break;
        }
    }
    ctx->rel_buf[base_len] = '\0';
    closedir(d);
    return rc;
}

static CLEFT_WT_NOINLINE bool read_safe_include_file(const char *src_wt_real, const char *name, char *inc_path, uint8_t **raw_out, size_t *len_out) {
    struct stat st;
    if (cleft_path_join(inc_path, CLEFT_PATH_MAX, src_wt_real, name) != CLEFT_OK ||
        lstat(inc_path, &st) != 0) {
        return false;
    }
    if (S_ISLNK(st.st_mode) &&
        (cleft_path_realpath(inc_path, inc_path, CLEFT_PATH_MAX) != CLEFT_OK ||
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
        (!read_safe_include_file(src_wt_real, ".cleftinclude", p, &raw, &len) &&
         !read_safe_include_file(src_wt_real, ".worktreeinclude", p, &raw, &len))) {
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
    const char *idx_dirs[2] = {src_git_dir, dst_git_dir};
    memset(idxs, 0, sizeof(idxs));
    for (int ii = 0; ii < 2; ii++) {
        if (idx_dirs[ii] != NULL && idx_dirs[ii][0] != '\0' &&
            cleft_path_join(p, CLEFT_PATH_MAX, idx_dirs[ii], "index") == CLEFT_OK) {
            (void)cleft_index_read(p, alg, &idxs[ii]);
        }
    }

    inc_walk_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.src_wt_real = src_wt_real;
    ctx.dst_wt = dst_wt;
    ctx.src_idx = &idxs[0];
    ctx.dst_idx = &idxs[1];
    ctx.rules = rules;
    ctx.rule_count = rule_count;
    ctx.rel_buf = src_item;
    ctx.ltgt_buf = dst_item;
    ctx.rel_buf[0] = '\0';

    int root_fd = open(src_wt_real, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd >= 0) {
        (void)walk_include_dir(&ctx, root_fd, 0, false, -1, 0);
        close(root_fd);
    }

    if (ctx.stdin_buf.len > 0) {
        cleft_buf ci_out;
        cleft_buf_init(&ci_out);
        static const char *const ci_argv[] = {"check-ignore", "-z", "--stdin", NULL};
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
                    if (read_safe_symlink(AT_FDCWD, src_item, src_wt_real, key, p, CLEFT_PATH_MAX) &&
                        symlinkat(p, AT_FDCWD, dst_item) == 0) {
                        (*included_out)++;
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
        cleft_index_free(&idxs[ii]);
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
    bool joined = cleft_path_join(d->index_path, sizeof(d->index_path), idx_dir, "index") == CLEFT_OK;
    bool loaded = joined && cleft_index_read(d->index_path, alg, &d->index) == CLEFT_OK;
    if (loaded && (flags & 2u) != 0u && (d->index.has_unmerged || d->index.has_split_or_sparse || d->index.count == 0)) {
        cleft_index_free(&d->index);
        d->index_path[0] = '\0';
        return;
    }
    if (!loaded && (flags & 4u) == 0u) {
        d->index_path[0] = '\0';
        return;
    }
    cleft_copy_cstr(d->root_dir, sizeof(d->root_dir), root);
    if (joined) {
        d->dev = st.st_dev;
    } else {
        d->index_path[0] = '\0';
    }
    d->loaded = loaded;
    (*count)++;
}

static CLEFT_WT_COLD size_t load_donors(
    const cleft_repo *repo,
    const cleft_config *cfg,
    dev_t dest_dev,
    cleft_hash_alg alg,
    cleft_donor_wt donors[MAX_DONORS],
    char *buf,
    char *wts_dir,
    char *wt_root
) {
    size_t count = 0;

    if (!repo->is_bare && repo->top_level[0] != '\0') {
        try_add_donor(donors, &count, repo->top_level, repo->git_dir, dest_dev, alg, 4u);
    }

    struct stat dg_st;
    if (!cfg->is_bare &&
        cleft_path_dirname(repo->common_dir, buf, CLEFT_PATH_MAX) == CLEFT_OK &&
        cleft_joined_stat(buf, ".git", &dg_st, false) && S_ISDIR(dg_st.st_mode)) {
        try_add_donor(donors, &count, buf, repo->common_dir, dest_dev, alg, 0u);
    }

    DIR *d = cleft_opendir_joined(repo->common_dir, "worktrees", wts_dir, CLEFT_PATH_MAX);
    if (d == NULL) {
        return count;
    }
    while (count < MAX_DONORS && cleft_readdir_joined(d, wts_dir, buf, CLEFT_PATH_MAX) != NULL) {
        if (!cleft_joined_stat(buf, "MERGE_HEAD", NULL, false) &&
            cleft_resolve_admin_wt_root(buf, 1u | 2u | 8u, wt_root, CLEFT_PATH_MAX)) {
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

static CLEFT_WT_COLD const char *path_basename_ptr(const char *path) {
    size_t len = cleft_path_trim_len(path);
    for (size_t i = len; i > 0; i--) {
        if (path[i - 1] == '/') {
            return path + i;
        }
    }
    return path;
}

static CLEFT_WT_COLD int find_or_create_admin_dir(
    const char *common_dir,
    const char *base_name,
    bool create,
    char *admin_dir_out,
    size_t admin_sz
) {
    if (cleft_path_join(admin_dir_out, admin_sz, common_dir, "worktrees") != CLEFT_OK) {
        admin_dir_out[0] = '\0';
        return CLEFT_ERR_FORMAT;
    }
    if (create && cleft_mkdir_p(admin_dir_out, 0777) != CLEFT_OK) {
        admin_dir_out[0] = '\0';
        return CLEFT_ERR_IO;
    }
    size_t wlen = cleft_path_trim_len(admin_dir_out);
    if (wlen + 2 >= admin_sz) {
        admin_dir_out[0] = '\0';
        return CLEFT_ERR_FORMAT;
    }
    admin_dir_out[wlen++] = '/';
    char *cb = admin_dir_out + wlen;
    size_t avail = admin_sz - wlen;
    size_t cap = avail < 256 ? avail : 256;
    size_t out_l = 0;
    char prev = '\0';
    for (size_t i = 0; base_name[i] != '\0'; i++) {
        unsigned char c = (unsigned char)base_name[i];
        if (c == '/' || (c == '.' && prev == '.')) {
            continue;
        }
        if (out_l + 1 >= cap) {
            if (avail < 256) {
                admin_dir_out[0] = '\0';
                return CLEFT_ERR_FORMAT;
            }
            break;
        }
        char out_c = (char)c;
        if (c <= 0x20u || c == 0x7fu || strchr("~^:?*[\\", (int)c) != NULL ||
            (c == '{' && prev == '@') || (c == '.' && out_l == 0)) {
            out_c = '-';
        }
        cb[out_l++] = out_c;
        prev = (char)c;
    }
    while (out_l >= 5 && memcmp(cb + out_l - 5, ".lock", 5) == 0) {
        out_l -= 5;
    }
    if (out_l == 0) {
        cb[out_l++] = '-';
    }
    cb[out_l] = '\0';
    size_t base_len = wlen + out_l;
    for (unsigned suffix = 0; suffix < 10000; suffix++) {
        if (suffix > 0) {
            int n = snprintf(admin_dir_out + base_len, admin_sz - base_len, "%u", suffix);
            if (n < 0 || (size_t)n >= admin_sz - base_len) {
                admin_dir_out[0] = '\0';
                return CLEFT_ERR_FORMAT;
            }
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
    const char *commit_hex,
    const char *branch_name,
    bool detached,
    const cleft_stats *stats,
    const char *backend
) {
    cleft_buf j;
    cleft_buf_init(&j);
    cleft_json_append_kv(&j, "{\"ok\":true,\"backend\":", backend);
    cleft_json_append_kv(&j, ",\"path\":", dest_abs);
    cleft_json_append_kv(&j, ",\"commit\":", commit_hex);
    cleft_json_append_kv(&j, ",\"branch\":", (detached || branch_name[0] == '\0') ? NULL : branch_name);
    (void)cleft_buf_appendf(
        &j,
        ",\"detached\":%s,\"cloned_files\":%llu,\"dir_cloned_subtrees\":%llu,"
        "\"oid_donor_matches\":%llu,\"dedup_cloned_files\":%llu,\"materialized_files\":%llu,"
        "\"symlink_files\":%llu,\"gitlink_entries\":%llu,\"attr_fallback_files\":%llu,"
        "\"zero_byte_files\":%llu,\"skipped_sparse_files\":%llu,\"included_entries\":%llu",
        k_tf[detached],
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
    static const char *const argv[] = {"for-each-ref", "--format=%(refname)", "refs/remotes", NULL};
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
    const char *argv[7] = {"config", "--file", dst_path, "--unset-all", "core.worktree", NULL, NULL};
    (void)cleft_run_git_capture(NULL, argv, false, NULL);
    cleft_buf out;
    cleft_buf_init(&out);
    argv[3] = "--type=bool";
    argv[4] = "--get";
    argv[5] = "core.bare";
    if (cleft_run_git_trimmed(NULL, argv, false, &out) && strncmp(out.data, "true", 4) == 0) {
        argv[3] = "--unset-all";
        argv[4] = "core.bare";
        argv[5] = NULL;
        (void)cleft_run_git_capture(NULL, argv, false, NULL);
    }
    cleft_buf_free(&out);
}

static CLEFT_WT_NOINLINE void canonicalize_path_best(const char *path, char *out, size_t out_sz) {
    char (*b)[CLEFT_PATH_MAX] = malloc(2 * sizeof(*b));
    if (b == NULL) {
        cleft_copy_cstr(out, out_sz, path);
        return;
    }
    char *cur = b[0];
    char *prefix = b[1];
    cleft_copy_cstr(cur, CLEFT_PATH_MAX, path);
    cur[cleft_path_trim_len(cur)] = '\0';
    if (cleft_path_realpath(cur, out, out_sz) == CLEFT_OK) {
        free(b);
        return;
    }
    cleft_copy_cstr(prefix, CLEFT_PATH_MAX, cur);
    for (;;) {
        if (!cleft_path_step_parent(prefix, CLEFT_PATH_MAX)) {
            cleft_copy_cstr(out, out_sz, cur);
            break;
        }
        if (cleft_path_realpath(prefix, out, out_sz) == CLEFT_OK) {
            const char *rest = cur + strlen(prefix);
            while (*rest == '/') {
                rest++;
            }
            if (*rest != '\0' && cleft_path_join(out, out_sz, out, rest) != CLEFT_OK) {
                cleft_copy_cstr(out, out_sz, cur);
            }
            break;
        }
    }
    free(b);
}

static CLEFT_WT_COLD int check_existing_registered_worktree(
    const char *common_dir,
    const char *canon_dest,
    bool *is_locked_out
) {
    *is_locked_out = false;
    char (*b)[CLEFT_PATH_MAX] = malloc(3 * sizeof(*b));
    if (b == NULL) {
        return CLEFT_OK;
    }
    DIR *d = cleft_opendir_joined(common_dir, "worktrees", b[0], CLEFT_PATH_MAX);
    int rc = CLEFT_OK;
    if (d != NULL) {
        while (cleft_readdir_joined(d, b[0], b[1], CLEFT_PATH_MAX) != NULL) {
            if (cleft_resolve_admin_wt_root(b[1], 0u, b[2], CLEFT_PATH_MAX)) {
                canonicalize_path_best(b[2], b[2], CLEFT_PATH_MAX);
                if (strcmp(b[2], canon_dest) == 0) {
                    if (cleft_joined_stat(b[1], "locked", NULL, false)) {
                        *is_locked_out = true;
                    }
                    rc = CLEFT_ERR_EXISTS;
                    break;
                }
            }
        }
        closedir(d);
    }
    free(b);
    return rc;
}

static CLEFT_WT_COLD int acquire_wt_lock(const char *common_dir, char *lock_path, size_t lock_sz) {
    if (cleft_path_join(lock_path, lock_sz, common_dir, "cleft-worktree.lock") != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    char pbuf[32];
    for (int attempt = 0; attempt < 2500; attempt++) {
        int fd = open(lock_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
        if (fd >= 0) {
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
    unset_git_env();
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
    cleft_buf b;
    cleft_buf_init(&b);
    (void)cleft_buf_appendf(&b, "--require-cow: refusing fallback to git worktree add (%s)", reason);
    if (json_out) {
        emit_json_error("cleft", 128, reason, b.data);
    } else {
        (void)fatal_err("%s", b.data != NULL ? b.data : "");
    }
    cleft_buf_free(&b);
    return 128;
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
    } else {
        struct {
            cleft_stats st;
            cleft_oid head_oid;
            char hex[CLEFT_OID_MAX_HEXSZ + 1];
            char dest_buf[CLEFT_PATH_MAX];
        } *dj = calloc(1, sizeof(*dj));
        if (dj != NULL) {
            dj->st.ms_total = cleft_now_ms() - t_start;
            cleft_copy_cstr(dj->st.fallback_reason, sizeof(dj->st.fallback_reason), reason);
            const char *dest_abs =
                cleft_path_realpath(opts->dest_path, dj->dest_buf, sizeof(dj->dest_buf)) == CLEFT_OK
                    ? dj->dest_buf : opts->dest_path;
            dj->head_oid.len = CLEFT_OID_SHA1_RAWSZ;
            static const char *const rev_argv[] = {"rev-parse", "--verify", "-q", "HEAD", NULL};
            if (run_git_clean_line(dest_abs, rev_argv, &out_b)) {
                size_t hlen = strlen(out_b.data);
                cleft_hash_alg alg = hlen == CLEFT_OID_MAX_HEXSZ ? CLEFT_HASH_SHA256 : CLEFT_HASH_SHA1;
                if (cleft_oid_from_hex(out_b.data, hlen, alg, &dj->head_oid) != CLEFT_OK) {
                    dj->head_oid.len = (uint8_t)cleft_oid_rawsz(alg);
                }
            }
            cleft_oid_to_hex(&dj->head_oid, dj->hex);
            static const char *const sym_argv[] = {"symbolic-ref", "--short", "-q", "HEAD", NULL};
            bool is_detached = !run_git_clean_line(dest_abs, sym_argv, &out_b);
            emit_json_result(dest_abs, dj->hex, is_detached ? "" : out_b.data, is_detached, &dj->st, "git");
            free(dj);
        }
    }
    cleft_buf_free(&err_b);
    cleft_buf_free(&out_b);
    return rc;
}

static CLEFT_WT_COLD bool is_prev_branch_syntax(const char *s) {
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
    const struct stat *log_st,
    char *dir
) {
    if (log_exists) {
        return S_ISREG(log_st->st_mode) && access(full_log, W_OK) == 0;
    }
    struct stat anc_st;
    return cleft_path_dirname(full_log, dir, CLEFT_PATH_MAX) == CLEFT_OK &&
           find_existing_ancestor_dir(dir, dir, CLEFT_PATH_MAX, &anc_st) == CLEFT_OK &&
           access(dir, W_OK) == 0;
}

typedef struct {
    union {
        struct {
            cleft_stats stats;
            cleft_plan plan;
            cleft_cow_probe_result probe;
            cleft_oid head_commit;
            cleft_oid head_tree;
            cleft_oid target_commit;
            cleft_oid target_tree;
            cleft_config_extra src_extra;
            cleft_config_extra cfg_extra;
            const char *repo_cwd;
            const char *common_dir;
            const char *git_dir;
            const char *cleanup_del_reason;
            size_t donor_count;
            int fail_exit_code;
            bool wt_lock_held;
            bool branch_created;
            bool dest_created;
            bool admin_created;
            bool relative;
            bool detach;
            bool create_new_branch;
            bool overwrite_branch;
            bool check_admin_change;
            char target_hex[CLEFT_OID_MAX_HEXSZ + 1];
            cleft_config cfg;
            cleft_repo repo;
        };
        char hdr_pad[7 * CLEFT_PATH_MAX];
    };
    char dest_abs[CLEFT_PATH_MAX];
    union {
        char dest_parent[CLEFT_PATH_MAX];
        char admin_dir[CLEFT_PATH_MAX];
    };
    char target_full_ref[CLEFT_PATH_MAX];
    char target_short_branch[CLEFT_PATH_MAX];
    char resolved_branch_ref[CLEFT_PATH_MAX];
    char planned_admin[CLEFT_PATH_MAX];
    char source_head_full_ref[CLEFT_PATH_MAX];
    char wt_lock_path[CLEFT_PATH_MAX];
    char scratch[CLEFT_PATH_MAX];
    char scratch2[CLEFT_PATH_MAX];
    cleft_config src_cfg;
    cleft_odb odb;
    cleft_donor_wt donors[MAX_DONORS];
} add_ctx;

_Static_assert(offsetof(add_ctx, cfg.hash_alg) < CLEFT_PATH_MAX, "add_ctx cfg scalars exceed 4096");
_Static_assert(offsetof(add_ctx, dest_abs) == 7 * CLEFT_PATH_MAX, "add_ctx path slots not 4K aligned");

static CLEFT_WT_NOINLINE bool branch_moved_fallback(add_ctx *a) {
    if (a->detach || a->create_new_branch || a->target_full_ref[0] == '\0') {
        return false;
    }
    cleft_oid cur_branch_oid;
    if (cleft_refs_resolve_ref(a->git_dir, a->common_dir, a->cfg.hash_alg, a->target_full_ref, &cur_branch_oid) != CLEFT_OK ||
        !cleft_oid_eq(&cur_branch_oid, &a->target_commit)) {
        a->cleanup_del_reason = "branch_moved_concurrently";
        return true;
    }
    return false;
}

static CLEFT_WT_COLD bool admin_dir_changed(add_ctx *a) {
    if (a->check_admin_change && a->planned_admin[0] != '\0' && strcmp(a->admin_dir, a->planned_admin) != 0) {
        a->cleanup_del_reason = "admin_dir_changed";
        return true;
    }
    return false;
}

static CLEFT_WT_NOINLINE int check_target_branch_available(
    add_ctx *a,
    const cleft_add_opts *opts,
    bool check_df
) {
    if (check_df && cleft_refs_is_symref(a->common_dir, a->target_full_ref)) {
        return CLEFT_ERR_FALLBACK;
    }
    if (a->create_new_branch) {
        if (check_df && cleft_refs_has_df_conflict(a->common_dir, a->target_full_ref)) {
            (void)fatal_err("cannot lock ref '%s': ref conflict", a->target_full_ref);
            return CLEFT_ERR_EXISTS;
        }
        if (!a->overwrite_branch && cleft_refs_branch_exists(a->common_dir, a->target_full_ref)) {
            (void)fatal_err("a branch named '%s' already exists", a->target_short_branch);
            return CLEFT_ERR_EXISTS;
        }
    }
    if (a->overwrite_branch || opts->force == 0) {
        if (check_branch_in_use(&a->repo, &a->cfg, a->target_full_ref, a->scratch, CLEFT_PATH_MAX) != CLEFT_OK) {
            (void)fatal_err(
                a->overwrite_branch
                    ? "cannot force update the branch '%s' used by worktree at '%s'"
                    : "'%s' is already used by worktree at '%s'",
                a->target_short_branch,
                a->scratch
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

static CLEFT_WT_COLD int register_worktree_git(add_ctx *a, const cleft_add_opts *opts) {
    const char *reg_argv[24];
    size_t rk = 0;
    reg_argv[rk++] = "worktree";
    reg_argv[rk++] = "add";
    reg_argv[rk++] = "--no-checkout";
    if (opts->quiet || opts->json_output) {
        reg_argv[rk++] = "-q";
    }
    if (opts->relative_paths_explicit) {
        reg_argv[rk++] = a->relative ? "--relative-paths" : "--no-relative-paths";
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
    if (a->detach) {
        reg_argv[rk++] = "--detach";
    } else {
        reg_argv[rk++] = "--no-guess-remote";
        if (a->create_new_branch) {
            reg_argv[rk++] = a->overwrite_branch ? "-B" : "-b";
            reg_argv[rk++] = a->target_short_branch;
        }
    }
    reg_argv[rk++] = "--";
    reg_argv[rk++] = a->dest_abs;
    reg_argv[rk++] = (a->detach || a->create_new_branch) ? a->target_hex : a->target_short_branch;
    reg_argv[rk] = NULL;
    int grc = cleft_run_git_capture(a->repo_cwd, reg_argv, false, NULL);
    if (grc != 0) {
        a->fail_exit_code = grc;
        return CLEFT_ERR_GENERIC;
    }
    a->dest_created = true;
    if (a->create_new_branch && !a->overwrite_branch) {
        a->branch_created = true;
    }
    if (read_dotgit_gitdir(a->dest_abs, a->admin_dir, sizeof(a->admin_dir)) <= 0 ||
        cleft_path_realpath(a->admin_dir, a->admin_dir, sizeof(a->admin_dir)) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }
    a->admin_created = true;
    if (admin_dir_changed(a) || branch_moved_fallback(a)) {
        return CLEFT_ERR_FALLBACK;
    }
    return CLEFT_OK;
}

static CLEFT_WT_COLD int register_worktree_native(add_ctx *a, const cleft_add_opts *opts) {
    if (acquire_wt_lock(a->common_dir, a->wt_lock_path, sizeof(a->wt_lock_path)) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }
    a->wt_lock_held = true;

    bool locked_now = false;
    if (check_existing_registered_worktree(a->common_dir, a->dest_abs, &locked_now) != CLEFT_OK) {
        a->fail_exit_code = fatal_err("'%s' is already registered as a worktree", opts->dest_path);
        return CLEFT_ERR_EXISTS;
    }

    if (!a->detach && a->target_full_ref[0] != '\0') {
        int brc = check_target_branch_available(a, opts, false);
        if (brc != CLEFT_OK) {
            a->fail_exit_code = 128;
            return brc;
        }
    }

    const char *bname = path_basename_ptr(a->dest_abs);
    if (find_or_create_admin_dir(a->common_dir, bname, true, a->admin_dir, sizeof(a->admin_dir)) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }
    a->admin_created = true;
    if (admin_dir_changed(a)) {
        return CLEFT_ERR_FALLBACK;
    }

    if (write_joined_file(a->admin_dir, "locked", "initializing\n", 13) != CLEFT_OK ||
        mkdirat(AT_FDCWD, a->dest_abs, 0777) != 0) {
        return CLEFT_ERR_IO;
    }
    a->dest_created = true;

    if (write_joined_fmt(a->admin_dir, "gitdir", "%s/.git\n", a->dest_abs) != CLEFT_OK ||
        write_joined_file(a->admin_dir, "commondir", "../..\n", 6) != CLEFT_OK ||
        write_joined_fmt(a->dest_abs, ".git", "gitdir: %s\n", a->admin_dir) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }

    if (a->create_new_branch) {
        cleft_oid old_branch_oid;
        bool had_old_branch = a->overwrite_branch &&
            cleft_refs_resolve_ref(a->git_dir, a->common_dir, a->cfg.hash_alg, a->target_full_ref, &old_branch_oid) == CLEFT_OK;
        char *full_log = a->scratch;
        bool need_log = false;
        if (join_branch_reflog_path(a->common_dir, a->target_full_ref, full_log, CLEFT_PATH_MAX)) {
            struct stat log_st;
            bool log_exists = stat(full_log, &log_st) == 0;
            bool want_log = log_exists || (a->cfg_extra.log_all_ref_updates_explicit
                ? a->cfg_extra.log_all_ref_updates
                : !a->repo.is_bare);
            need_log = want_log && (!had_old_branch || !cleft_oid_eq(&old_branch_oid, &a->target_commit));
            if (need_log && !reflog_path_writable(full_log, log_exists, &log_st, a->scratch2)) {
                a->cleanup_del_reason = "reflog_unwritable";
                return CLEFT_ERR_FALLBACK;
            }
        }
        if (cleft_refs_write_branch(a->common_dir, a->target_full_ref, &a->target_commit, a->overwrite_branch) != CLEFT_OK) {
            a->fail_exit_code = fatal_err("a branch named '%s' already exists", a->target_short_branch);
            return CLEFT_ERR_EXISTS;
        }
        a->branch_created = !had_old_branch;
        if (need_log) {
            const char *from_desc = opts->commit_ish != NULL ? opts->commit_ish : "HEAD";
            snprintf(a->scratch2, 512, had_old_branch ? "branch: Reset to %s" : "branch: Created from %s", from_desc);
            if (append_reflog_entry(full_log, a->cfg.hash_alg, had_old_branch ? &old_branch_oid : NULL, &a->target_commit, a->scratch2) != CLEFT_OK) {
                if (had_old_branch) {
                    (void)cleft_refs_write_branch(a->common_dir, a->target_full_ref, &old_branch_oid, true);
                }
                return CLEFT_ERR_IO;
            }
        }
    }

    if (write_joined_fmt(
            a->admin_dir,
            "HEAD",
            a->detach ? "%s\n" : "ref: %s\n",
            a->detach ? a->target_hex : a->target_full_ref) != CLEFT_OK) {
        return CLEFT_ERR_IO;
    }

    if (branch_moved_fallback(a)) {
        return CLEFT_ERR_FALLBACK;
    }

    (void)unlink(a->wt_lock_path);
    a->wt_lock_held = false;

    if (!a->cfg_extra.log_all_ref_updates_explicit || a->cfg_extra.log_all_ref_updates) {
        (void)write_reflog_head(a->admin_dir, a->cfg.hash_alg, &a->target_commit, a->scratch);
    }

    if (a->cfg.worktree_config &&
        cleft_path_join(a->scratch, CLEFT_PATH_MAX, a->git_dir, "config.worktree") == CLEFT_OK &&
        cleft_path_join(a->scratch2, CLEFT_PATH_MAX, a->admin_dir, "config.worktree") == CLEFT_OK) {
        copy_worktree_config_filtered(a->scratch, a->scratch2);
    }
    if (a->cfg.sparse_checkout) {
        uint8_t *sc_raw = NULL;
        size_t sc_len = 0;
        if (cleft_read_joined_file(a->git_dir, "info/sparse-checkout", &sc_raw, &sc_len) != CLEFT_OK) {
            (void)cleft_read_joined_file(a->common_dir, "info/sparse-checkout", &sc_raw, &sc_len);
        }
        if (sc_raw != NULL) {
            if (cleft_path_join(a->scratch, CLEFT_PATH_MAX, a->admin_dir, "info") == CLEFT_OK &&
                cleft_mkdir_p(a->scratch, 0777) == CLEFT_OK) {
                (void)write_joined_file(a->scratch, "sparse-checkout", sc_raw, sc_len);
            }
            free(sc_raw);
        }
    }
    return CLEFT_OK;
}

static CLEFT_WT_COLD const char *upstream_ref_for_new_branch(const add_ctx *a, const cleft_add_opts *opts) {
    const char *up_ref = a->resolved_branch_ref;
    if (up_ref[0] == '\0' &&
        (opts->commit_ish == NULL || strcmp(opts->commit_ish, "HEAD") == 0 || strcmp(opts->commit_ish, "@") == 0) &&
        strncmp(a->source_head_full_ref, "refs/heads/", 11) == 0) {
        up_ref = a->source_head_full_ref;
    }
    const char *rslash = strncmp(up_ref, "refs/remotes/", 13) == 0 ? strchr(up_ref + 13, '/') : NULL;
    bool is_remote = rslash != NULL && cleft_lines_contain(
        a->src_extra.configured_remotes,
        a->src_extra.configured_remotes_len,
        up_ref + 13,
        (size_t)(rslash - (up_ref + 13))
    );
    cleft_auto_setup_merge m = a->src_extra.auto_setup_merge;
    bool ok = (m == CLEFT_ASM_TRUE && is_remote) ||
              (m == CLEFT_ASM_ALWAYS && (is_remote || strncmp(up_ref, "refs/heads/", 11) == 0)) ||
              (m == CLEFT_ASM_SIMPLE && is_remote && strcmp(rslash + 1, a->target_short_branch) == 0);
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

static CLEFT_WT_COLD void emit_add_summary(add_ctx *a, const cleft_add_opts *opts, int hook_rc) {
    if (opts->json_output) {
        if (hook_rc != 0) {
            emit_json_error("cleft", hook_rc, NULL, "post-checkout hook failed");
        } else {
            emit_json_result(a->dest_abs, a->target_hex, a->target_short_branch, a->detach, &a->stats, "cleft");
        }
    } else if (!opts->quiet) {
        extract_commit_subject(&a->odb, &a->target_commit, a->scratch, 256);
        fprintf(
            stderr,
            "Preparing worktree (%s%.*s%s)\nHEAD is now at %.7s %s\n",
            a->detach ? "detached HEAD " : (a->create_new_branch ? "new branch '" : "checking out '"),
            a->detach ? 7 : (int)strlen(a->target_short_branch),
            a->detach ? a->target_hex : a->target_short_branch,
            a->detach ? "" : "'",
            a->target_hex,
            a->scratch
        );
    }
}

static CLEFT_WT_NOINLINE double stamp_ms(double *prev) {
    double now = cleft_now_ms();
    double dt = now - *prev;
    *prev = now;
    return dt;
}

CLEFT_WT_COLD int cleft_cmd_add(const cleft_add_opts *opts) {
    double t_start = cleft_now_ms();
    double t_prev = t_start;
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
    bool odb_open = false;
    bool plan_built = false;

    if (cleft_repo_discover(NULL, &a->repo) != CLEFT_OK) {
        ret = fatal_err("not a git repository (or any of the parent directories): .git");
        goto out;
    }

    a->common_dir = a->repo.common_dir;
    a->git_dir = a->repo.git_dir;
    const char *repo_cwd = a->repo.is_bare ? a->git_dir : a->repo.top_level;
    a->repo_cwd = repo_cwd;

    (void)cleft_read_head_symref(
        a->git_dir,
        a->scratch,
        sizeof(a->scratch),
        a->source_head_full_ref,
        sizeof(a->source_head_full_ref)
    );

    (void)cleft_config_load_ex(
        a->git_dir,
        a->common_dir,
        repo_cwd,
        a->scratch[0] != '\0' ? a->scratch : NULL,
        &a->src_cfg,
        &a->src_extra
    );
    del_reason = config_delegate_reason(&a->src_cfg, &a->src_extra, a->common_dir, repo_cwd, false);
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
    if (check_existing_registered_worktree(a->common_dir, a->scratch, &reg_locked) != CLEFT_OK) {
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

    a->donor_count = load_donors(&a->repo, &a->cfg, dest_parent_st.st_dev, a->cfg.hash_alg, a->donors, a->scratch2, a->target_full_ref, a->resolved_branch_ref);
    a->target_full_ref[0] = '\0';
    a->resolved_branch_ref[0] = '\0';
    if (a->repo.is_bare && a->donor_count == 0) {
        del_reason = "bare_repo_no_donor";
        goto do_delegate;
    }

    const char *probe_donor_dir = a->donor_count > 0 ? a->donors[0].root_dir : repo_cwd;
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

    a->relative = opts->relative_paths_explicit ? opts->relative_paths_value : a->cfg.relative_worktrees;

    a->stats.ms_preflight = stamp_ms(&t_prev);

    if (cleft_odb_open(&a->odb, a->common_dir, a->cfg.hash_alg) != CLEFT_OK) {
        del_reason = "odb_open_failed";
        goto do_delegate;
    }
    odb_open = true;

    if (a->odb.has_promisor_pack) {
        del_reason = "promisor_repo";
        goto do_delegate;
    }

    bool have_head = false;
    if (cleft_refs_read_head(a->git_dir, a->common_dir, a->cfg.hash_alg, &a->head_commit, NULL, 0) == CLEFT_OK &&
        cleft_refs_commit_tree(&a->odb, &a->head_commit, &a->head_tree, NULL, NULL) == CLEFT_OK) {
        have_head = true;
    }

    a->detach = opts->detach;
    const char *spec = opts->commit_ish != NULL ? opts->commit_ish : "HEAD";

    if (!have_head && !a->detach && opts->commit_ish == NULL) {
        del_reason = "unborn_head";
        goto do_delegate;
    }

    const char *branch_src = NULL;
    if (opts->new_branch != NULL) {
        a->detach = false;
        a->create_new_branch = true;
        a->overwrite_branch = opts->force_branch;
        branch_src = opts->new_branch;
    } else if (!a->detach && opts->commit_ish == NULL) {
        branch_src = path_basename_ptr(a->dest_abs);
    } else if (!a->detach && opts->commit_ish != NULL &&
               strncmp(opts->commit_ish, "refs/", 5) != 0 &&
               cleft_refs_branch_exists(a->common_dir, opts->commit_ish)) {
        branch_src = opts->commit_ish;
    }
    if (branch_src != NULL) {
        cleft_copy_cstr(a->target_short_branch, sizeof(a->target_short_branch), branch_src);
        snprintf(a->target_full_ref, sizeof(a->target_full_ref), "refs/heads/%s", branch_src);
        if (opts->new_branch == NULL) {
            if (opts->commit_ish != NULL || cleft_refs_branch_exists(a->common_dir, a->target_full_ref)) {
                a->create_new_branch = false;
                spec = a->target_full_ref;
            } else if (a->src_extra.guess_remote) {
                del_reason = "guess_remote";
                goto do_delegate;
            } else {
                a->create_new_branch = true;
                spec = "HEAD";
            }
        }
    }

    if (a->create_new_branch && !cleft_refs_is_valid_branch_name(a->target_short_branch)) {
        ret = fatal_err("'%s' is not a valid branch name", a->target_short_branch);
        goto out;
    }
    if (opts->new_branch != NULL && opts->commit_ish != NULL) {
        int amb = is_ambiguous_start_point(a->git_dir, a->common_dir, a->cfg.hash_alg, opts->commit_ish);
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
            a->git_dir,
            a->common_dir,
            repo_cwd,
            &a->odb,
            spec,
            &a->target_commit,
            &a->target_tree,
            a->resolved_branch_ref,
            sizeof(a->resolved_branch_ref)) != CLEFT_OK) {
        if (opts->new_branch == NULL && !a->detach && opts->commit_ish != NULL &&
            (a->src_extra.has_custom_fetch ||
             has_dwim_remote_branch(repo_cwd, opts->commit_ish, a->src_extra.default_remote))) {
            del_reason = "guess_remote";
            goto do_delegate;
        }
        ret = fatal_err("invalid reference: %s", spec);
        goto out;
    }
    cleft_oid_to_hex(&a->target_commit, a->target_hex);

    if (opts->new_branch == NULL && !a->detach && opts->commit_ish != NULL && a->target_full_ref[0] == '\0') {
        if (strncmp(a->resolved_branch_ref, "refs/heads/", 11) == 0 &&
            strcmp(a->resolved_branch_ref + 11, opts->commit_ish) == 0) {
            cleft_copy_cstr(a->target_full_ref, sizeof(a->target_full_ref), a->resolved_branch_ref);
            cleft_copy_cstr(a->target_short_branch, sizeof(a->target_short_branch), a->resolved_branch_ref + 11);
        } else {
            a->detach = true;
        }
    }

    const char *up_ref = NULL;
    if (a->create_new_branch && !(opts->track_explicit && !opts->track_value)) {
        if (a->src_extra.auto_setup_merge == CLEFT_ASM_INHERIT) {
            del_reason = "auto_setup_merge_inherit";
            goto do_delegate;
        }
        if (a->src_extra.has_custom_fetch && a->src_extra.auto_setup_merge != CLEFT_ASM_FALSE) {
            del_reason = "custom_fetch_tracking";
            goto do_delegate;
        }
        up_ref = upstream_ref_for_new_branch(a, opts);
        if (up_ref != NULL && cleft_joined_stat(a->common_dir, "config.lock", NULL, false)) {
            del_reason = "config_locked";
            goto do_delegate;
        }
    }

    if (a->src_extra.has_onbranch_include || a->src_extra.has_gitdir_include) {
        const char *match_gd = a->git_dir;
        if (find_or_create_admin_dir(a->common_dir, path_basename_ptr(a->dest_abs), false, a->planned_admin, sizeof(a->planned_admin)) == CLEFT_OK) {
            match_gd = a->planned_admin;
        }
        (void)cleft_config_load_target(
            a->git_dir,
            match_gd,
            a->common_dir,
            repo_cwd,
            (!a->detach && a->target_short_branch[0] != '\0') ? a->target_short_branch : NULL,
            &a->cfg,
            &a->cfg_extra
        );
        del_reason = config_delegate_reason(&a->cfg, &a->cfg_extra, a->common_dir, repo_cwd, true);
        if (del_reason != NULL) {
            goto do_delegate;
        }
    }

    if (!a->detach && a->target_full_ref[0] != '\0') {
        int brc = check_target_branch_available(a, opts, true);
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
        a->common_dir,
        a->git_dir,
        repo_cwd,
        have_head ? &a->head_tree : NULL,
        &a->target_commit,
        &a->target_tree,
        a->donors,
        a->donor_count,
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

    a->stats.ms_plan = stamp_ms(&t_prev);

    struct sigaction old_sa[3];
    set_cancel_signals(true, old_sa);

    a->cleanup_del_reason = "materialize_fallback";
    a->check_admin_change = a->src_extra.has_gitdir_include || a->cfg_extra.has_gitdir_include;
    a->admin_dir[0] = '\0';

    rc = a->relative ? register_worktree_git(a, opts) : register_worktree_native(a, opts);
    if (rc != CLEFT_OK) {
        goto cleanup_fail;
    }

    (void)write_joined_fmt(a->admin_dir, "ORIG_HEAD", "%s\n", a->target_hex);

    if (up_ref != NULL) {
        int uprc = run_set_upstream(repo_cwd, up_ref, a->target_short_branch);
        if (uprc != 0) {
            a->fail_exit_code = uprc > 0 ? uprc : 128;
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
        }
    }

    a->stats.ms_register = stamp_ms(&t_prev);

    rc = cleft_cow_materialize(
        &a->cfg,
        opts,
        &a->odb,
        a->donors,
        a->donor_count,
        a->dest_abs,
        &a->plan,
        &a->stats,
        &g_cleft_cancel
    );
    if (rc != CLEFT_OK || g_cleft_cancel != 0) {
        goto cleanup_fail;
    }

    a->stats.ms_materialize = stamp_ms(&t_prev);

    int index_ver = opts->index_version_override != 0
        ? opts->index_version_override
        : (a->cfg.index_version_explicit ? a->cfg.index_version : 4);

    if (cleft_path_join(a->scratch, sizeof(a->scratch), a->admin_dir, "index") != CLEFT_OK) {
        rc = CLEFT_ERR_FORMAT;
        goto cleanup_fail;
    }

    if (write_plan_index(a->scratch, index_ver, a->cfg.hash_alg, &a->plan) != CLEFT_OK) {
        rc = CLEFT_ERR_IO;
        goto cleanup_fail;
    }

    if (a->plan.attr_checkout_count > 0) {
        if (run_attr_checkout_hybrid(a->admin_dir, a->dest_abs, &a->plan) != CLEFT_OK ||
            write_plan_index(a->scratch, index_ver, a->cfg.hash_alg, &a->plan) != CLEFT_OK) {
            rc = CLEFT_ERR_IO;
            goto cleanup_fail;
        }
    }

    if (branch_moved_fallback(a)) {
        rc = CLEFT_ERR_FALLBACK;
        goto cleanup_fail;
    }

    a->stats.ms_index = stamp_ms(&t_prev);

    if (!a->relative) {
        finalize_worktree_lock(a->admin_dir, opts);
    }

    bool do_include = opts->include_explicit ? opts->include_ignored : a->cfg.auto_include;
    if (do_include && !a->repo.is_bare && a->repo.top_level[0] != '\0') {
        (void)apply_include_file(a->repo.top_level, a->git_dir, a->dest_abs, a->admin_dir, a->cfg.hash_alg, &a->stats.included_entries);
    }

    int hook_rc = 0;
    if (hook_exists_exec(&a->src_cfg, a->common_dir, repo_cwd, "post-checkout", a->scratch, sizeof(a->scratch))) {
        hook_rc = run_post_checkout_hook(a->scratch, a->dest_abs, a->cfg.hash_alg, a->target_hex, opts->json_output);
    }

    set_cancel_signals(false, old_sa);
    a->stats.ms_total = cleft_now_ms() - t_start;
    emit_add_summary(a, opts, hook_rc);
    ret = hook_rc;
    goto out;

cleanup_fail:
    if (a->wt_lock_held) {
        (void)unlink(a->wt_lock_path);
    }
    if (a->dest_created) {
        (void)cleft_rm_rf(a->dest_abs);
    }
    if (a->admin_created && a->admin_dir[0] != '\0') {
        (void)cleft_rm_rf(a->admin_dir);
    }
    if (a->branch_created && a->target_full_ref[0] != '\0') {
        (void)cleft_refs_delete_branch(a->common_dir, a->target_full_ref);
        if (join_branch_reflog_path(a->common_dir, a->target_full_ref, a->scratch, sizeof(a->scratch))) {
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
    if (a->fail_exit_code != 0) {
        ret = a->fail_exit_code;
        goto out;
    }
    if (rc == CLEFT_ERR_NOTFOUND || rc == CLEFT_ERR_FORMAT) {
        ret = fatal_err("failed to materialize worktree");
        goto out;
    }
    del_reason = a->cleanup_del_reason;

do_delegate:
out:
    if (plan_built) {
        cleft_plan_free(&a->plan);
    }
    free_donors(a->donors, a->donor_count);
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
    struct {
        cleft_repo repo;
        cleft_repo dest_repo;
        cleft_config cfg;
        char dest_abs[CLEFT_PATH_MAX];
    } *w = calloc(1, sizeof(*w));
    if (w == NULL) {
        return 1;
    }
    int rc = 0;
    if (cleft_repo_discover(NULL, &w->repo) != CLEFT_OK || w->repo.is_bare) {
        rc = fatal_err("not in a git worktree");
    } else if (cleft_path_realpath(dest_wt_path, w->dest_abs, sizeof(w->dest_abs)) != CLEFT_OK) {
        rc = fatal_err("destination path '%s' does not exist", dest_wt_path);
    } else {
        (void)cleft_config_load(w->repo.git_dir, w->repo.common_dir, w->repo.top_level, &w->cfg);
        const char *dest_git_dir =
            (cleft_repo_discover(w->dest_abs, &w->dest_repo) == CLEFT_OK && !w->dest_repo.is_bare)
                ? w->dest_repo.git_dir : NULL;
        uint64_t count = 0;
        (void)apply_include_file(w->repo.top_level, w->repo.git_dir, w->dest_abs, dest_git_dir, w->cfg.hash_alg, &count);
        if (json_output) {
            cleft_buf j;
            cleft_buf_init(&j);
            cleft_json_append_kv(&j, "{\"ok\":true,\"path\":", w->dest_abs);
            (void)cleft_buf_appendf(&j, ",\"included_entries\":%llu}\n", (unsigned long long)count);
            cleft_flush_buf_stdout(&j);
        } else {
            printf("Cloned %llu ignored cache entries into %s\n", (unsigned long long)count, w->dest_abs);
        }
    }
    free(w);
    return rc;
}

CLEFT_WT_COLD int cleft_cmd_doctor(bool json_output) {
    cleft_bump_nofile();
    struct {
        cleft_cow_probe_result probe;
        char cwd[CLEFT_PATH_MAX];
        cleft_repo repo;
        cleft_config cfg;
    } *d = calloc(1, sizeof(*d));
    if (d == NULL || getcwd(d->cwd, sizeof(d->cwd)) == NULL) {
        free(d);
        return 1;
    }
    bool in_repo = cleft_repo_discover(d->cwd, &d->repo) == CLEFT_OK;
    cleft_config_init(&d->cfg);
    if (in_repo) {
        (void)cleft_config_load(d->repo.git_dir, d->repo.common_dir, d->repo.is_bare ? d->repo.git_dir : d->repo.top_level, &d->cfg);
    }
    const char *probe_dir = (in_repo && !d->repo.is_bare) ? d->repo.top_level : d->cwd;
    (void)cleft_cow_probe(probe_dir, probe_dir, &d->probe);
    int idx_ver = d->cfg.index_version_explicit ? d->cfg.index_version : 4;
    const char *obj_fmt = d->cfg.hash_alg == CLEFT_HASH_SHA256 ? "sha256" : "sha1";

    static const char *const k_yn[2] = {"no", "yes"};
    if (json_output) {
        cleft_buf j;
        cleft_buf_init(&j);
        (void)cleft_buf_appendf(&j, "{\"version\":\"" CLEFT_VERSION "\",\"cow_supported\":%s", k_tf[d->probe.supported]);
        cleft_json_append_kv(&j, ",\"filesystem\":", d->probe.fs_type);
        (void)cleft_buf_appendf(
            &j,
            ",\"extent_shared_verified\":%s,\"case_sensitive\":%s,\"rlimit_nofile\":%ld,"
            "\"in_git_repo\":%s,\"index_version_default\":%d,\"object_format\":\"%s\"",
            k_tf[d->probe.extent_shared_verified],
            k_tf[d->probe.case_sensitive],
            d->probe.rlimit_nofile,
            k_tf[in_repo],
            idx_ver,
            obj_fmt
        );
        cleft_json_append_kv(&j, ",\"detail\":", d->probe.detail);
        (void)cleft_buf_append_str(&j, "}\n");
        cleft_flush_buf_stdout(&j);
    } else {
        printf(
            "cleft " CLEFT_VERSION "\n"
            "filesystem:       %s\n"
            "cow_supported:    %s (%s)\n"
            "extent_verified:  %s\n"
            "case_sensitive:   %s\n"
            "rlimit_nofile:    %ld\n"
            "index_version:    %d%s\n",
            d->probe.fs_type,
            k_yn[d->probe.supported],
            d->probe.detail,
            k_yn[d->probe.extent_shared_verified],
            k_yn[d->probe.case_sensitive],
            d->probe.rlimit_nofile,
            idx_ver,
            d->cfg.index_version_explicit ? " (configured)" : " (default v4)"
        );
        if (in_repo) {
            printf("object_format:    %s\n", obj_fmt);
        }
    }
    free(d);
    return 0;
}
