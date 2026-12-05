#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "config.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(__clang__)
#define CLEFT_CFG_COLD __attribute__((cold, minsize))
#else
#define CLEFT_CFG_COLD __attribute__((cold))
#endif

typedef struct {
    cleft_config *cfg;
    cleft_config_extra *extra;
    const char *git_dir;
    const char *target_branch;
    bool in_worktree_cfg;
} cfg_parse_ctx;

void cleft_config_init(cleft_config *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->index_version = 4;
    cfg->index_version_explicit = false;
    cfg->file_mode = true;
    cfg->trust_ctime = true;
    cfg->symlinks = true;
    cfg->auto_include = true;
    cfg->hash_alg = CLEFT_HASH_SHA1;
}

static bool str_eq_ci(const char *a, const char *b) {
    while (*a != '\0' && *b != '\0') {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool str_prefix_ci(const char *s, const char *pref) {
    while (*pref != '\0') {
        if (*s == '\0' || tolower((unsigned char)*s) != tolower((unsigned char)*pref)) {
            return false;
        }
        s++;
        pref++;
    }
    return true;
}

CLEFT_CFG_COLD bool cleft_config_parse_bool(const char *v, bool fallback) {
    if (v == NULL) {
        return true;
    }
    if (*v == '\0') {
        return false;
    }
    if (str_eq_ci(v, "true") || str_eq_ci(v, "yes") || str_eq_ci(v, "on")) {
        return true;
    }
    if (str_eq_ci(v, "false") || str_eq_ci(v, "no") || str_eq_ci(v, "off")) {
        return false;
    }
    char *endp = NULL;
    errno = 0;
    long long n = strtoll(v, &endp, 0);
    if (endp != v && *endp == '\0' && errno == 0) {
        return n != 0;
    }
    return fallback;
}

static bool parse_bool_val(const char *v, bool fallback) {
    return cleft_config_parse_bool(v, fallback);
}

static CLEFT_CFG_COLD void copy_path_cfg(char *dst, size_t dst_sz, const char *val) {
    if (val[0] == '~' && (val[1] == '/' || val[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home != NULL) {
            if (val[1] == '/') {
                (void)cleft_path_join(dst, dst_sz, home, val + 2);
            } else {
                snprintf(dst, dst_sz, "%s", home);
            }
            return;
        }
    }
    snprintf(dst, dst_sz, "%s", val);
}

static CLEFT_CFG_COLD bool onbranch_pattern_matches(const char *pattern, const char *branch) {
    if (branch == NULL || branch[0] == '\0' || pattern == NULL || pattern[0] == '\0') {
        return false;
    }
    size_t plen = strlen(pattern);
    if (pattern[plen - 1] == '/') {
        char pat[CLEFT_PATH_MAX];
        if (plen + 3 > sizeof(pat)) {
            return false;
        }
        memcpy(pat, pattern, plen);
        pat[plen] = '*';
        pat[plen + 1] = '*';
        pat[plen + 2] = '\0';
        return cleft_gitignore_match_path(pat, branch, true, false, false);
    }
    return cleft_gitignore_match_path(pattern, branch, true, false, false);
}

static CLEFT_CFG_COLD void resolve_include_path(const char *base_file, const char *val, char *out, size_t out_sz) {
    if (val[0] == '/' || (val[0] == '~' && (val[1] == '/' || val[1] == '\0'))) {
        copy_path_cfg(out, out_sz, val);
        return;
    }
    if (base_file != NULL && base_file[0] != '\0') {
        char base_dir[CLEFT_PATH_MAX];
        if (cleft_path_dirname(base_file, base_dir, sizeof(base_dir)) == CLEFT_OK &&
            cleft_path_join(out, out_sz, base_dir, val) == CLEFT_OK) {
            return;
        }
    }
    snprintf(out, out_sz, "%s", val);
}

static CLEFT_CFG_COLD __attribute__((noinline)) bool gitdir_pattern_matches(
    const char *base_file,
    const char *pattern,
    const char *git_dir,
    bool icase
) {
    if (git_dir == NULL || git_dir[0] == '\0' || pattern == NULL || pattern[0] == '\0') {
        return false;
    }
    char expanded[CLEFT_PATH_MAX];
    if (pattern[0] == '~' && pattern[1] == '/') {
        if (getenv("HOME") == NULL) {
            return false;
        }
        resolve_include_path(base_file, pattern, expanded, sizeof(expanded));
    } else if (pattern[0] == '.' && pattern[1] == '/') {
        if (base_file == NULL || base_file[0] == '\0') {
            return false;
        }
        resolve_include_path(base_file, pattern + 2, expanded, sizeof(expanded));
    } else if (pattern[0] == '/') {
        snprintf(expanded, sizeof(expanded), "%s", pattern);
    } else {
        snprintf(expanded, sizeof(expanded), "**/%s", pattern);
    }
    size_t elen = strlen(expanded);
    bool trailing_slash = elen > 0 && expanded[elen - 1] == '/';
    if (trailing_slash) {
        if (elen + 2 >= sizeof(expanded)) {
            return false;
        }
        expanded[elen++] = '*';
        expanded[elen++] = '*';
        expanded[elen] = '\0';
    }
    const char *gd_cmp = git_dir;
    char gd_lo[CLEFT_PATH_MAX];
    if (icase) {
        for (size_t i = 0; expanded[i] != '\0'; i++) {
            expanded[i] = (char)tolower((unsigned char)expanded[i]);
        }
        size_t i = 0;
        while (git_dir[i] != '\0' && i + 1 < sizeof(gd_lo)) {
            gd_lo[i] = (char)tolower((unsigned char)git_dir[i]);
            i++;
        }
        gd_lo[i] = '\0';
        gd_cmp = gd_lo;
    }
    return cleft_gitignore_match_path(expanded, gd_cmp, true, false, false);
}

static void parse_config_file(const char *path, cfg_parse_ctx *ctx, int depth);

static CLEFT_CFG_COLD __attribute__((noinline)) void include_config_path(const char *base_file, const char *val, cfg_parse_ctx *ctx, int depth) {
    if (val != NULL && val[0] != '\0' && depth < 10) {
        char inc_path[CLEFT_PATH_MAX];
        resolve_include_path(base_file, val, inc_path, sizeof(inc_path));
        parse_config_file(inc_path, ctx, depth + 1);
    }
}

static CLEFT_CFG_COLD void apply_config_kv(
    cfg_parse_ctx *ctx,
    const char *base_file,
    int depth,
    const char *section,
    const char *subsection,
    const char *key,
    const char *val
) {
    cleft_config *cfg = ctx->cfg;
    cleft_config_extra *extra = ctx->extra;
    if (str_eq_ci(section, "include")) {
        if (str_eq_ci(key, "path")) {
            if (depth == 0 && ctx->in_worktree_cfg && extra != NULL && val != NULL && val[0] != '\0' &&
                val[0] != '/' && !(val[0] == '~' && (val[1] == '/' || val[1] == '\0'))) {
                extra->has_worktree_rel_include = true;
            }
            include_config_path(base_file, val, ctx, depth);
        }
        return;
    }
    if (str_eq_ci(section, "includeif")) {
        bool rel_inc = depth == 0 && ctx->in_worktree_cfg && extra != NULL && val != NULL && val[0] != '\0' &&
                       val[0] != '/' && !(val[0] == '~' && (val[1] == '/' || val[1] == '\0'));
        if (subsection != NULL && str_prefix_ci(subsection, "onbranch:")) {
            if (extra != NULL) {
                extra->has_onbranch_include = true;
                if (rel_inc) {
                    extra->has_worktree_rel_include = true;
                }
            }
            if (str_eq_ci(key, "path") && onbranch_pattern_matches(subsection + 9, ctx->target_branch)) {
                include_config_path(base_file, val, ctx, depth);
            }
            return;
        }
        if (subsection != NULL && (str_prefix_ci(subsection, "gitdir:") || str_prefix_ci(subsection, "gitdir/i:"))) {
            bool icase = str_prefix_ci(subsection, "gitdir/i:");
            const char *gpat = subsection + (icase ? 9 : 7);
            if (extra != NULL) {
                extra->has_gitdir_include = true;
                if (rel_inc || (depth == 0 && ctx->in_worktree_cfg && gpat[0] == '.' && gpat[1] == '/')) {
                    extra->has_worktree_rel_include = true;
                }
            }
            if (str_eq_ci(key, "path") && gitdir_pattern_matches(base_file, gpat, ctx->git_dir, icase)) {
                include_config_path(base_file, val, ctx, depth);
            }
            return;
        }
        cfg->has_include_if = true;
        return;
    }
    if (str_eq_ci(section, "hook")) {
        cfg->has_config_hooks = true;
        return;
    }
    if (str_eq_ci(section, "remote")) {
        if (str_eq_ci(key, "promisor") && parse_bool_val(val, false)) {
            cfg->has_promisor = true;
        } else if (extra != NULL && subsection != NULL && *subsection != '\0' &&
                   str_eq_ci(key, "fetch") && val != NULL) {
            char std_spec[512];
            int sn = snprintf(std_spec, sizeof(std_spec), "refs/heads/*:refs/remotes/%s/*", subsection);
            const char *fv = val[0] == '+' ? val + 1 : val;
            if (sn < 0 || (size_t)sn >= sizeof(std_spec) || strcmp(fv, std_spec) != 0) {
                extra->has_custom_fetch = true;
            }
        }
        return;
    }
    if (subsection != NULL && *subsection != '\0') {
        return;
    }
    if (str_eq_ci(section, "index")) {
        if (str_eq_ci(key, "version") && val != NULL) {
            int iv = atoi(val);
            if (iv >= 2 && iv <= 4) {
                cfg->index_version = iv;
                cfg->index_version_explicit = true;
            }
        }
        return;
    }
    if (str_eq_ci(section, "cleft")) {
        if (str_eq_ci(key, "autoinclude")) {
            cfg->auto_include = parse_bool_val(val, cfg->auto_include);
        }
        return;
    }
    if (str_eq_ci(section, "branch")) {
        if (extra != NULL && str_eq_ci(key, "autosetupmerge")) {
            if (val != NULL && str_eq_ci(val, "always")) {
                extra->auto_setup_merge = CLEFT_ASM_ALWAYS;
            } else if (val != NULL && str_eq_ci(val, "simple")) {
                extra->auto_setup_merge = CLEFT_ASM_SIMPLE;
            } else if (val != NULL && str_eq_ci(val, "inherit")) {
                extra->auto_setup_merge = CLEFT_ASM_INHERIT;
            } else {
                extra->auto_setup_merge = parse_bool_val(val, true) ? CLEFT_ASM_TRUE : CLEFT_ASM_FALSE;
            }
        }
        return;
    }
    if (str_eq_ci(section, "checkout")) {
        if (extra != NULL && str_eq_ci(key, "defaultremote") && val != NULL) {
            snprintf(extra->default_remote, sizeof(extra->default_remote), "%s", val);
        }
        return;
    }
    if (str_eq_ci(section, "attr")) {
        if (extra != NULL && str_eq_ci(key, "tree")) {
            extra->has_attr_tree = val != NULL && val[0] != '\0';
        }
        return;
    }
    if (str_eq_ci(section, "core")) {
        if (str_eq_ci(key, "bare")) {
            cfg->is_bare = parse_bool_val(val, cfg->is_bare);
        } else if (str_eq_ci(key, "ignorecase")) {
            cfg->ignore_case = parse_bool_val(val, cfg->ignore_case);
        } else if (str_eq_ci(key, "filemode")) {
            cfg->file_mode = parse_bool_val(val, cfg->file_mode);
        } else if (str_eq_ci(key, "trustctime")) {
            cfg->trust_ctime = parse_bool_val(val, cfg->trust_ctime);
        } else if (str_eq_ci(key, "symlinks")) {
            cfg->symlinks = parse_bool_val(val, cfg->symlinks);
        } else if (str_eq_ci(key, "autocrlf")) {
            cfg->autocrlf = parse_bool_val(val, false) || (val != NULL && str_eq_ci(val, "input"));
        } else if (str_eq_ci(key, "eol")) {
            cfg->eol_crlf = val != NULL && str_eq_ci(val, "crlf");
        } else if (str_eq_ci(key, "sparsecheckout")) {
            cfg->sparse_checkout = parse_bool_val(val, cfg->sparse_checkout);
        } else if (str_eq_ci(key, "sparsecheckoutcone")) {
            cfg->sparse_checkout_cone = parse_bool_val(val, cfg->sparse_checkout_cone);
        } else if (str_eq_ci(key, "hookspath") && val != NULL) {
            copy_path_cfg(cfg->hooks_path, sizeof(cfg->hooks_path), val);
        } else if (str_eq_ci(key, "attributesfile") && val != NULL) {
            copy_path_cfg(cfg->attributes_file, sizeof(cfg->attributes_file), val);
        } else if (str_eq_ci(key, "excludesfile") && val != NULL) {
            copy_path_cfg(cfg->excludes_file, sizeof(cfg->excludes_file), val);
        } else if (str_eq_ci(key, "fsmonitor")) {
            cfg->has_fsmonitor = parse_bool_val(val, true);
        } else if (extra != NULL && str_eq_ci(key, "logallrefupdates")) {
            extra->log_all_ref_updates_explicit = true;
            extra->log_all_ref_updates = (val != NULL && str_eq_ci(val, "always")) || parse_bool_val(val, true);
        } else if (extra != NULL && str_eq_ci(key, "sharedrepository")) {
            extra->shared_repository = !(val != NULL && str_eq_ci(val, "umask")) && parse_bool_val(val, true);
        }
        return;
    }
    if (str_eq_ci(section, "extensions")) {
        if (str_eq_ci(key, "partialclone")) {
            cfg->has_promisor = true;
        } else if (str_eq_ci(key, "objectformat")) {
            if (val != NULL && str_eq_ci(val, "sha256")) {
                cfg->hash_alg = CLEFT_HASH_SHA256;
            } else {
                cfg->hash_alg = CLEFT_HASH_SHA1;
            }
        } else if (str_eq_ci(key, "worktreeconfig")) {
            cfg->worktree_config = parse_bool_val(val, false);
        } else if (str_eq_ci(key, "refstorage")) {
            cfg->has_reftable = val != NULL && str_eq_ci(val, "reftable");
        }
        return;
    }
    if (str_eq_ci(section, "worktree")) {
        if (str_eq_ci(key, "userelativepaths")) {
            cfg->relative_worktrees = parse_bool_val(val, false);
        } else if (extra != NULL && str_eq_ci(key, "guessremote")) {
            extra->guess_remote = parse_bool_val(val, false);
        }
        return;
    }
}

static CLEFT_CFG_COLD void apply_dotted_kv(
    cfg_parse_ctx *ctx,
    const char *base_file,
    const char *key_part,
    size_t key_len,
    const char *val_part
) {
    const char *first_dot = memchr(key_part, '.', key_len);
    if (first_dot == NULL) {
        return;
    }
    const char *last_dot = first_dot;
    for (const char *p = first_dot + 1; p < key_part + key_len; p++) {
        if (*p == '.') {
            last_dot = p;
        }
    }
    char section[128];
    char subsection[256];
    char key[128];
    size_t sl = (size_t)(first_dot - key_part);
    if (sl >= sizeof(section)) {
        sl = sizeof(section) - 1;
    }
    memcpy(section, key_part, sl);
    section[sl] = '\0';
    if (last_dot > first_dot) {
        size_t subl = (size_t)(last_dot - first_dot - 1);
        if (subl >= sizeof(subsection)) {
            subl = sizeof(subsection) - 1;
        }
        memcpy(subsection, first_dot + 1, subl);
        subsection[subl] = '\0';
    } else {
        subsection[0] = '\0';
    }
    size_t kl = (size_t)((key_part + key_len) - (last_dot + 1));
    if (kl >= sizeof(key)) {
        kl = sizeof(key) - 1;
    }
    memcpy(key, last_dot + 1, kl);
    key[kl] = '\0';
    apply_config_kv(ctx, base_file, 0, section, subsection, key, val_part);
}

static CLEFT_CFG_COLD void parse_config_file(const char *path, cfg_parse_ctx *ctx, int depth) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(path, &raw, &len) != CLEFT_OK) {
        return;
    }
    char section[128] = {0};
    char subsection[256] = {0};
    size_t i = 0;
    while (i < len) {
        while (i < len && (raw[i] == ' ' || raw[i] == '\t' || raw[i] == '\r' || raw[i] == '\n')) {
            i++;
        }
        if (i >= len) {
            break;
        }
        if (raw[i] == '#' || raw[i] == ';') {
            while (i < len && raw[i] != '\n') {
                i++;
            }
            continue;
        }
        if (raw[i] == '[') {
            i++;
            section[0] = '\0';
            subsection[0] = '\0';
            size_t sl = 0;
            while (i < len && raw[i] != ']' && raw[i] != ' ' && raw[i] != '\t' && raw[i] != '\n') {
                if (sl + 1 < sizeof(section)) {
                    section[sl++] = (char)raw[i];
                }
                i++;
            }
            section[sl] = '\0';
            while (i < len && (raw[i] == ' ' || raw[i] == '\t')) {
                i++;
            }
            if (i < len && raw[i] == '"') {
                i++;
                size_t subl = 0;
                while (i < len && raw[i] != '"' && raw[i] != '\n') {
                    if (raw[i] == '\\' && i + 1 < len) {
                        i++;
                    }
                    if (subl + 1 < sizeof(subsection)) {
                        subsection[subl++] = (char)raw[i];
                    }
                    i++;
                }
                subsection[subl] = '\0';
            }
            while (i < len && raw[i] != '\n') {
                i++;
            }
            continue;
        }
        char key[128];
        size_t kl = 0;
        while (i < len && raw[i] != '=' && raw[i] != '\n' && raw[i] != '#' && raw[i] != ';') {
            if (raw[i] != ' ' && raw[i] != '\t' && raw[i] != '\r') {
                if (kl + 1 < sizeof(key)) {
                    key[kl++] = (char)raw[i];
                }
            }
            i++;
        }
        key[kl] = '\0';
        char val[CLEFT_PATH_MAX];
        size_t vl = 0;
        bool has_eq = false;
        if (i < len && raw[i] == '=') {
            has_eq = true;
            i++;
            while (i < len && (raw[i] == ' ' || raw[i] == '\t')) {
                i++;
            }
            bool in_quote = false;
            while (i < len && raw[i] != '\n') {
                if (!in_quote && (raw[i] == '#' || raw[i] == ';')) {
                    while (i < len && raw[i] != '\n') {
                        i++;
                    }
                    break;
                }
                if (raw[i] == '"') {
                    in_quote = !in_quote;
                    i++;
                    continue;
                }
                if (raw[i] == '\\' && i + 1 < len) {
                    char next = (char)raw[i + 1];
                    char outc = next;
                    if (next == 'n') {
                        outc = '\n';
                    } else if (next == 't') {
                        outc = '\t';
                    } else if (next == 'b') {
                        outc = '\b';
                    } else if (next == '\r' || next == '\n') {
                        i += (next == '\r' && i + 2 < len && raw[i + 2] == '\n') ? 3 : 2;
                        continue;
                    }
                    if (vl + 1 < sizeof(val)) {
                        val[vl++] = outc;
                    }
                    i += 2;
                    continue;
                }
                if (raw[i] != '\r' && vl + 1 < sizeof(val)) {
                    val[vl++] = (char)raw[i];
                }
                i++;
            }
            while (!in_quote && vl > 0 && (val[vl - 1] == ' ' || val[vl - 1] == '\t')) {
                vl--;
            }
        } else {
            while (i < len && raw[i] != '\n') {
                i++;
            }
        }
        val[vl] = '\0';
        if (section[0] != '\0' && kl > 0) {
            apply_config_kv(ctx, path, depth, section, subsection, key, has_eq ? val : NULL);
        }
    }
    free(raw);
}

static CLEFT_CFG_COLD void apply_env_config(cfg_parse_ctx *ctx) {
    const char *cnt_s = getenv("GIT_CONFIG_COUNT");
    if (cnt_s != NULL && cnt_s[0] != '\0') {
        char *endp = NULL;
        long cnt = strtol(cnt_s, &endp, 10);
        if (endp != NULL && *endp == '\0' && cnt > 0 && cnt <= 4096) {
            for (long idx = 0; idx < cnt; idx++) {
                char kenv[48];
                char venv[48];
                snprintf(kenv, sizeof(kenv), "GIT_CONFIG_KEY_%ld", idx);
                snprintf(venv, sizeof(venv), "GIT_CONFIG_VALUE_%ld", idx);
                const char *k = getenv(kenv);
                const char *v = getenv(venv);
                if (k != NULL && k[0] != '\0') {
                    apply_dotted_kv(ctx, NULL, k, strlen(k), v);
                }
            }
        }
    }
    const char *params = getenv("GIT_CONFIG_PARAMETERS");
    if (params != NULL && params[0] != '\0') {
        const char *p = params;
        while (*p != '\0') {
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            if (*p == '\0') {
                break;
            }
            cleft_buf tok;
            cleft_buf_init(&tok);
            size_t eq_pos = SIZE_MAX;
            while (*p != '\0' && *p != ' ' && *p != '\t') {
                if (*p == '\'') {
                    p++;
                    while (*p != '\0' && *p != '\'') {
                        (void)cleft_buf_append_ch(&tok, *p++);
                    }
                    if (*p == '\'') {
                        p++;
                    }
                } else if (*p == '\\' && p[1] != '\0') {
                    (void)cleft_buf_append_ch(&tok, p[1]);
                    p += 2;
                } else {
                    if (*p == '=' && eq_pos == SIZE_MAX) {
                        eq_pos = tok.len;
                    }
                    (void)cleft_buf_append_ch(&tok, *p++);
                }
            }
            if (tok.len > 0) {
                if (eq_pos == SIZE_MAX) {
                    const char *eq = memchr(tok.data, '=', tok.len);
                    if (eq != NULL) {
                        eq_pos = (size_t)(eq - tok.data);
                    }
                }
                size_t klen = eq_pos != SIZE_MAX ? eq_pos : tok.len;
                const char *v = eq_pos != SIZE_MAX ? tok.data + eq_pos + 1 : NULL;
                apply_dotted_kv(ctx, NULL, tok.data, klen, v);
            }
            cleft_buf_free(&tok);
        }
    }
}

static CLEFT_CFG_COLD int load_config_via_git(const char *worktree_dir, cfg_parse_ctx *ctx) {
    cleft_buf out;
    cleft_buf_init(&out);
    const char *argv[] = {"config", "--null", "--list", NULL};
    int rc = cleft_run_git(worktree_dir, argv, &out, NULL, NULL, 0);
    if (rc != 0) {
        cleft_buf_free(&out);
        return CLEFT_ERR_GENERIC;
    }
    cleft_config_init(ctx->cfg);
    if (ctx->extra != NULL) {
        memset(ctx->extra, 0, sizeof(*ctx->extra));
    }
    size_t pos = 0;
    while (pos < out.len) {
        const char *rec = out.data + pos;
        size_t rlen = strlen(rec);
        pos += rlen + 1;
        const char *nl = memchr(rec, '\n', rlen);
        const char *key_part = rec;
        size_t key_len = nl != NULL ? (size_t)(nl - rec) : rlen;
        const char *val_part = nl != NULL ? nl + 1 : NULL;
        apply_dotted_kv(ctx, NULL, key_part, key_len, val_part);
    }
    cleft_buf_free(&out);
    return CLEFT_OK;
}

CLEFT_CFG_COLD int cleft_config_load_target(
    const char *config_git_dir,
    const char *match_git_dir,
    const char *common_dir,
    const char *worktree_dir,
    const char *target_branch,
    cleft_config *cfg,
    cleft_config_extra *extra
) {
    cleft_config_init(cfg);
    if (extra != NULL) {
        memset(extra, 0, sizeof(*extra));
    }
    cfg_parse_ctx ctx;
    ctx.cfg = cfg;
    ctx.extra = extra;
    ctx.git_dir = match_git_dir;
    ctx.target_branch = target_branch;
    ctx.in_worktree_cfg = false;

    const char *nosystem = getenv("GIT_CONFIG_NOSYSTEM");
    bool skip_system = nosystem != NULL && nosystem[0] != '\0' && parse_bool_val(nosystem, false);
    if (!skip_system) {
        const char *sys_override = getenv("GIT_CONFIG_SYSTEM");
        if (sys_override != NULL) {
            if (sys_override[0] != '\0') {
                parse_config_file(sys_override, &ctx, 0);
            }
        } else {
            parse_config_file("/etc/gitconfig", &ctx, 0);
        }
    }

    const char *global_override = getenv("GIT_CONFIG_GLOBAL");
    const char *home = getenv("HOME");
    const char *xdg = getenv("XDG_CONFIG_HOME");
    char path[CLEFT_PATH_MAX];
    if (global_override != NULL) {
        if (global_override[0] != '\0') {
            parse_config_file(global_override, &ctx, 0);
        }
    } else {
        if (xdg != NULL && xdg[0] != '\0') {
            if (cleft_path_join(path, sizeof(path), xdg, "git/config") == CLEFT_OK) {
                parse_config_file(path, &ctx, 0);
            }
        } else if (home != NULL && home[0] != '\0') {
            if (cleft_path_join(path, sizeof(path), home, ".config/git/config") == CLEFT_OK) {
                parse_config_file(path, &ctx, 0);
            }
        }
        if (home != NULL && home[0] != '\0') {
            if (cleft_path_join(path, sizeof(path), home, ".gitconfig") == CLEFT_OK) {
                parse_config_file(path, &ctx, 0);
            }
        }
    }
    if (cleft_path_join(path, sizeof(path), common_dir, "config") == CLEFT_OK) {
        parse_config_file(path, &ctx, 0);
    }
    if (cfg->worktree_config && config_git_dir != NULL) {
        if (cleft_path_join(path, sizeof(path), config_git_dir, "config.worktree") == CLEFT_OK) {
            ctx.in_worktree_cfg = true;
            parse_config_file(path, &ctx, 0);
            ctx.in_worktree_cfg = false;
        }
    }
    apply_env_config(&ctx);
    bool custom_target = config_git_dir != NULL && match_git_dir != NULL && strcmp(config_git_dir, match_git_dir) != 0;
    if (cfg->has_include_if && worktree_dir != NULL && !custom_target &&
        !(extra != NULL && extra->has_onbranch_include)) {
        (void)load_config_via_git(worktree_dir, &ctx);
    }
    if (!cfg->has_reftable && common_dir != NULL &&
        cleft_path_join(path, sizeof(path), common_dir, "reftable") == CLEFT_OK) {
        struct stat rst;
        if (stat(path, &rst) == 0 && S_ISDIR(rst.st_mode)) {
            cfg->has_reftable = true;
        }
    }
    return CLEFT_OK;
}

CLEFT_CFG_COLD int cleft_config_load_ex(
    const char *git_dir,
    const char *common_dir,
    const char *worktree_dir,
    const char *target_branch,
    cleft_config *cfg,
    cleft_config_extra *extra
) {
    return cleft_config_load_target(git_dir, git_dir, common_dir, worktree_dir, target_branch, cfg, extra);
}

int cleft_config_load(const char *git_dir, const char *common_dir, const char *worktree_dir, cleft_config *cfg) {
    return cleft_config_load_ex(git_dir, common_dir, worktree_dir, NULL, cfg, NULL);
}
