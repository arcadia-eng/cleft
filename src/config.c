#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "config.h"
#include "util.h"

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__clang__)
#define CLEFT_CFG_COLD __attribute__((cold, minsize))
#else
#define CLEFT_CFG_COLD __attribute__((cold))
#endif

typedef struct {
    cleft_config *cfg;
    cleft_config_extra *extra;
    const char *git_dir;
    const char *logical_git_dir;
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

static CLEFT_CFG_COLD bool parse_cfg_bool(const char *v, bool fallback, cleft_config_extra *extra) {
    int r = cleft_parse_git_bool(v, false);
    if (r < 0) {
        if (extra != NULL) {
            extra->has_invalid_config = true;
        }
        return fallback;
    }
    return r != 0;
}

CLEFT_CFG_COLD bool cleft_config_parse_bool(const char *v, bool fallback) {
    return parse_cfg_bool(v, fallback, NULL);
}

static CLEFT_CFG_COLD bool has_posix_bracket(const char *s) {
    for (const char *p = s; p != NULL && *p != '\0'; p++) {
        if (p[0] == '[' && (p[1] == ':' || p[1] == '=' || p[1] == '.')) {
            return true;
        }
    }
    return false;
}

static CLEFT_CFG_COLD void copy_path_cfg(char *dst, size_t dst_sz, const char *val) {
    (void)cleft_resolve_tilde_path(val, NULL, false, dst, dst_sz);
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
    char base_dir[CLEFT_PATH_MAX];
    const char *bd = (base_file != NULL && base_file[0] != '\0' &&
                      cleft_path_dirname(base_file, base_dir, sizeof(base_dir)) == CLEFT_OK)
        ? base_dir : NULL;
    (void)cleft_resolve_tilde_path(val, bd, false, out, out_sz);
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
        cleft_copy_cstr(expanded, sizeof(expanded), pattern);
    } else {
        snprintf(expanded, sizeof(expanded), "**/%s", pattern);
    }
    size_t elen = strlen(expanded);
    if (elen > 0 && expanded[elen - 1] == '/') {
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
        cleft_copy_cstr(gd_lo, sizeof(gd_lo), git_dir);
        char *bufs[2] = {expanded, gd_lo};
        for (int k = 0; k < 2; k++) {
            for (size_t i = 0; bufs[k][i] != '\0'; i++) {
                if (bufs[k][i] >= 'A' && bufs[k][i] <= 'Z') {
                    bufs[k][i] = (char)(bufs[k][i] + ('a' - 'A'));
                }
            }
        }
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

typedef struct {
    const char *key;
    uint16_t off;
    uint8_t sec;
    uint8_t mode;
} cfg_bool_ent;

typedef struct {
    const char *key;
    uint16_t off;
} cfg_path_ent;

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
    bool rel_inc = depth == 0 && ctx->in_worktree_cfg && extra != NULL && val != NULL && val[0] != '\0' &&
                   val[0] != '/' && !(val[0] == '~' && (val[1] == '/' || val[1] == '\0'));
    static const char *const k_secs[12] = {
        "include", "includeif", "hook", "remote",
        "core", "extensions", "worktree", "index",
        "cleft", "branch", "checkout", "attr"
    };
    int sec = -1;
    for (int i = 0; i < 12; i++) {
        if (cleft_str_eq_ci(section, k_secs[i])) {
            sec = i;
            break;
        }
    }
    if (sec < 0 || (sec >= 4 && subsection != NULL && *subsection != '\0')) {
        return;
    }
    static const cfg_bool_ent k_bools[13] = {
        {"bare", (uint16_t)offsetof(cleft_config, is_bare), 4, 2},
        {"ignorecase", (uint16_t)offsetof(cleft_config, ignore_case), 4, 2},
        {"filemode", (uint16_t)offsetof(cleft_config, file_mode), 4, 2},
        {"trustctime", (uint16_t)offsetof(cleft_config, trust_ctime), 4, 2},
        {"symlinks", (uint16_t)offsetof(cleft_config, symlinks), 4, 2},
        {"sparsecheckout", (uint16_t)offsetof(cleft_config, sparse_checkout), 4, 2},
        {"sparsecheckoutcone", (uint16_t)offsetof(cleft_config, sparse_checkout_cone), 4, 2},
        {"fsmonitor", (uint16_t)offsetof(cleft_config, has_fsmonitor), 4, 1},
        {"ignorestat", (uint16_t)offsetof(cleft_config_extra, ignore_stat), 4, 3},
        {"worktreeconfig", (uint16_t)offsetof(cleft_config, worktree_config), 5, 0},
        {"userelativepaths", (uint16_t)offsetof(cleft_config, relative_worktrees), 6, 0},
        {"guessremote", (uint16_t)offsetof(cleft_config_extra, guess_remote), 6, 3},
        {"autoinclude", (uint16_t)offsetof(cleft_config, auto_include), 8, 2}
    };
    for (size_t i = 0; i < 13; i++) {
        if ((int)k_bools[i].sec == sec && cleft_str_eq_ci(key, k_bools[i].key)) {
            cleft_config_extra *inv = k_bools[i].sec != 8 ? extra : NULL;
            if (k_bools[i].mode == 3) {
                if (extra != NULL) {
                    *(bool *)((char *)extra + k_bools[i].off) = parse_cfg_bool(val, false, inv);
                }
            } else {
                bool *dst = (bool *)((char *)cfg + k_bools[i].off);
                bool fb = k_bools[i].mode == 2 ? *dst : (k_bools[i].mode != 0);
                *dst = parse_cfg_bool(val, fb, inv);
            }
            return;
        }
    }
    switch (sec) {
        case 0:
            if (cleft_str_eq_ci(key, "path")) {
                if (rel_inc) {
                    extra->has_worktree_rel_include = true;
                }
                include_config_path(base_file, val, ctx, depth);
            }
            break;
        case 1:
            if (has_posix_bracket(subsection)) {
                cfg->has_include_if = true;
                if (extra != NULL) {
                    extra->has_onbranch_include = true;
                }
            } else if (subsection != NULL && cleft_str_prefix_ci(subsection, "onbranch:")) {
                if (extra != NULL) {
                    extra->has_onbranch_include = true;
                    if (rel_inc) {
                        extra->has_worktree_rel_include = true;
                    }
                }
                if (cleft_str_eq_ci(key, "path") && onbranch_pattern_matches(subsection + 9, ctx->target_branch)) {
                    include_config_path(base_file, val, ctx, depth);
                }
            } else if (subsection != NULL &&
                       (cleft_str_prefix_ci(subsection, "gitdir:") || cleft_str_prefix_ci(subsection, "gitdir/i:"))) {
                bool icase = subsection[6] == '/';
                const char *gpat = subsection + (icase ? 9 : 7);
                if (extra != NULL) {
                    extra->has_gitdir_include = true;
                    if (rel_inc || (depth == 0 && ctx->in_worktree_cfg && gpat[0] == '.' && gpat[1] == '/')) {
                        extra->has_worktree_rel_include = true;
                    }
                }
                if (cleft_str_eq_ci(key, "path") &&
                    (gitdir_pattern_matches(base_file, gpat, ctx->git_dir, icase) ||
                     (ctx->logical_git_dir != NULL && ctx->logical_git_dir[0] != '\0' &&
                      gitdir_pattern_matches(base_file, gpat, ctx->logical_git_dir, icase)))) {
                    include_config_path(base_file, val, ctx, depth);
                }
            } else {
                cfg->has_include_if = true;
            }
            break;
        case 2:
            cfg->has_config_hooks = true;
            break;
        case 3:
            if (cleft_str_eq_ci(key, "promisor") && cleft_config_parse_bool(val, false)) {
                cfg->has_promisor = true;
            } else if (extra != NULL && subsection != NULL && *subsection != '\0') {
                if (strchr(subsection, '/') != NULL) {
                    extra->has_custom_fetch = true;
                } else if ((cleft_str_eq_ci(key, "fetch") || cleft_str_eq_ci(key, "url")) && val != NULL) {
                    size_t rlen = strlen(subsection);
                    bool found = false;
                    size_t pos = 0;
                    while (pos < extra->configured_remotes_len) {
                        const char *nl = memchr(extra->configured_remotes + pos, '\n', extra->configured_remotes_len - pos);
                        size_t elen = nl != NULL ? (size_t)(nl - (extra->configured_remotes + pos)) : (extra->configured_remotes_len - pos);
                        if (elen == rlen && memcmp(extra->configured_remotes + pos, subsection, rlen) == 0) {
                            found = true;
                            break;
                        }
                        pos += elen + 1;
                    }
                    if (!found) {
                        if (extra->configured_remotes_len + rlen + 1 < sizeof(extra->configured_remotes)) {
                            memcpy(extra->configured_remotes + extra->configured_remotes_len, subsection, rlen);
                            extra->configured_remotes[extra->configured_remotes_len + rlen] = '\n';
                            extra->configured_remotes_len += rlen + 1;
                            extra->configured_remotes[extra->configured_remotes_len] = '\0';
                        } else {
                            extra->has_custom_fetch = true;
                        }
                    }
                    if (cleft_str_eq_ci(key, "fetch")) {
                        char std_spec[512];
                        int sn = snprintf(std_spec, sizeof(std_spec), "refs/heads/*:refs/remotes/%s/*", subsection);
                        const char *fv = val[0] == '+' ? val + 1 : val;
                        if (sn < 0 || (size_t)sn >= sizeof(std_spec) || strcmp(fv, std_spec) != 0) {
                            extra->has_custom_fetch = true;
                        }
                    }
                }
            }
            break;
        case 4: {
            static const cfg_path_ent k_core_paths[3] = {
                {"hookspath", (uint16_t)offsetof(cleft_config, hooks_path)},
                {"attributesfile", (uint16_t)offsetof(cleft_config, attributes_file)},
                {"excludesfile", (uint16_t)offsetof(cleft_config, excludes_file)}
            };
            if (val != NULL) {
                for (size_t i = 0; i < 3; i++) {
                    if (cleft_str_eq_ci(key, k_core_paths[i].key)) {
                        copy_path_cfg((char *)cfg + k_core_paths[i].off, CLEFT_PATH_MAX, val);
                        return;
                    }
                }
            }
            if (cleft_str_eq_ci(key, "autocrlf")) {
                cfg->autocrlf = (val != NULL && cleft_str_eq_ci(val, "input")) || parse_cfg_bool(val, false, extra);
            } else if (cleft_str_eq_ci(key, "eol")) {
                cfg->eol_crlf = val != NULL && cleft_str_eq_ci(val, "crlf");
            } else if (extra != NULL && cleft_str_eq_ci(key, "logallrefupdates")) {
                extra->log_all_ref_updates_explicit = true;
                extra->log_all_ref_updates = (val != NULL && cleft_str_eq_ci(val, "always")) || parse_cfg_bool(val, true, extra);
            } else if (extra != NULL && cleft_str_eq_ci(key, "sharedrepository")) {
                extra->shared_repository = !(val != NULL && cleft_str_eq_ci(val, "umask")) && cleft_config_parse_bool(val, true);
            }
            break;
        }
        case 5:
            if (cleft_str_eq_ci(key, "partialclone")) {
                cfg->has_promisor = true;
            } else if (cleft_str_eq_ci(key, "objectformat")) {
                cfg->hash_alg = (val != NULL && cleft_str_eq_ci(val, "sha256")) ? CLEFT_HASH_SHA256 : CLEFT_HASH_SHA1;
            } else if (cleft_str_eq_ci(key, "refstorage")) {
                cfg->has_reftable = val != NULL && cleft_str_eq_ci(val, "reftable");
            }
            break;
        case 7:
            if (cleft_str_eq_ci(key, "version") && val != NULL) {
                int iv = atoi(val);
                if (iv >= 2 && iv <= 4) {
                    cfg->index_version = iv;
                    cfg->index_version_explicit = true;
                }
            }
            break;
        case 9:
            if (extra != NULL && cleft_str_eq_ci(key, "autosetupmerge")) {
                static const char *const k_asm[3] = {"always", "simple", "inherit"};
                static const cleft_auto_setup_merge k_asm_v[3] = {CLEFT_ASM_ALWAYS, CLEFT_ASM_SIMPLE, CLEFT_ASM_INHERIT};
                for (int i = 0; i < 3; i++) {
                    if (val != NULL && cleft_str_eq_ci(val, k_asm[i])) {
                        extra->auto_setup_merge = k_asm_v[i];
                        return;
                    }
                }
                extra->auto_setup_merge = parse_cfg_bool(val, true, extra) ? CLEFT_ASM_TRUE : CLEFT_ASM_FALSE;
            }
            break;
        case 10:
            if (extra != NULL && cleft_str_eq_ci(key, "defaultremote") && val != NULL) {
                cleft_copy_cstr(extra->default_remote, sizeof(extra->default_remote), val);
            }
            break;
        case 11:
            if (extra != NULL && cleft_str_eq_ci(key, "tree")) {
                extra->has_attr_tree = val != NULL && val[0] != '\0';
            }
            break;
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

static size_t cfg_skip_eol(const uint8_t *raw, size_t i, size_t len) {
    while (i < len && raw[i] != '\n') {
        i++;
    }
    return i;
}

static size_t cfg_skip_hws(const uint8_t *raw, size_t i, size_t len) {
    while (i < len && (raw[i] == ' ' || raw[i] == '\t')) {
        i++;
    }
    return i;
}

static CLEFT_CFG_COLD void parse_config_file(const char *path, cfg_parse_ctx *ctx, int depth) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(path, &raw, &len) != CLEFT_OK) {
        return;
    }
    char section[128] = {0};
    char subsection[256] = {0};
    size_t i = (len >= 3 && raw[0] == 0xefu && raw[1] == 0xbbu && raw[2] == 0xbfu) ? 3 : 0;
    while (i < len) {
        while (i < len && (raw[i] == ' ' || raw[i] == '\t' || raw[i] == '\r' || raw[i] == '\n')) {
            i++;
        }
        if (i >= len) {
            break;
        }
        if (raw[i] == '#' || raw[i] == ';') {
            i = cfg_skip_eol(raw, i, len);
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
            i = cfg_skip_hws(raw, i, len);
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
            i = cfg_skip_eol(raw, i, len);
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
            i = cfg_skip_hws(raw, i + 1, len);
            bool in_quote = false;
            while (i < len && raw[i] != '\n') {
                if (!in_quote && (raw[i] == '#' || raw[i] == ';')) {
                    i = cfg_skip_eol(raw, i, len);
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
            i = cfg_skip_eol(raw, i, len);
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

static CLEFT_CFG_COLD __attribute__((noinline)) void parse_joined_config_file(const char *dir, const char *rel, cfg_parse_ctx *ctx) {
    char path[CLEFT_PATH_MAX];
    if (dir != NULL && dir[0] != '\0' && cleft_path_join(path, sizeof(path), dir, rel) == CLEFT_OK) {
        parse_config_file(path, ctx, 0);
    }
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
    bool custom_target = config_git_dir != NULL && match_git_dir != NULL && strcmp(config_git_dir, match_git_dir) != 0;
    char logical_git_dir[CLEFT_PATH_MAX];
    logical_git_dir[0] = '\0';
    if (!custom_target && worktree_dir != NULL && match_git_dir != NULL) {
        const char *pwd = getenv("PWD");
        char phys[CLEFT_PATH_MAX];
        struct stat st_p;
        struct stat st_c;
        if (pwd != NULL && pwd[0] == '/' && getcwd(phys, sizeof(phys)) != NULL &&
            strcmp(pwd, phys) != 0 && stat(pwd, &st_p) == 0 && stat(phys, &st_c) == 0 &&
            st_p.st_dev == st_c.st_dev && st_p.st_ino == st_c.st_ino) {
            size_t wt_len = strlen(worktree_dir);
            if (wt_len > 0 &&
                strncmp(phys, worktree_dir, wt_len) == 0 && (phys[wt_len] == '\0' || phys[wt_len] == '/') &&
                strncmp(match_git_dir, worktree_dir, wt_len) == 0 && (match_git_dir[wt_len] == '\0' || match_git_dir[wt_len] == '/')) {
                const char *sub = phys + wt_len;
                size_t sub_len = strlen(sub);
                size_t pwd_len = strlen(pwd);
                const char *gtail = match_git_dir + wt_len;
                size_t gtail_len = strlen(gtail);
                if (pwd_len >= sub_len && memcmp(pwd + pwd_len - sub_len, sub, sub_len) == 0) {
                    size_t lwt_len = pwd_len - sub_len;
                    if (lwt_len + gtail_len < sizeof(logical_git_dir)) {
                        memcpy(logical_git_dir, pwd, lwt_len);
                        memcpy(logical_git_dir + lwt_len, gtail, gtail_len + 1);
                    }
                }
            }
        }
    }
    cfg_parse_ctx ctx;
    ctx.cfg = cfg;
    ctx.extra = extra;
    ctx.git_dir = match_git_dir;
    ctx.logical_git_dir = logical_git_dir;
    ctx.target_branch = target_branch;
    ctx.in_worktree_cfg = false;

    const char *nosystem = getenv("GIT_CONFIG_NOSYSTEM");
    bool skip_system = nosystem != NULL && nosystem[0] != '\0' && cleft_config_parse_bool(nosystem, false);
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
        bool has_xdg = xdg != NULL && xdg[0] != '\0';
        parse_joined_config_file(has_xdg ? xdg : home, has_xdg ? "git/config" : ".config/git/config", &ctx);
        parse_joined_config_file(home, ".gitconfig", &ctx);
    }
    parse_joined_config_file(common_dir, "config", &ctx);
    if (cfg->worktree_config) {
        ctx.in_worktree_cfg = true;
        parse_joined_config_file(config_git_dir, "config.worktree", &ctx);
        ctx.in_worktree_cfg = false;
    }
    apply_env_config(&ctx);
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
