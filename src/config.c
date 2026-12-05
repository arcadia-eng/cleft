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

static CLEFT_CFG_COLD __attribute__((noinline)) bool cfg_val_eq_ci(const char *val, const char *lit) {
    return val != NULL && cleft_str_eq_ci(val, lit);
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

static CLEFT_CFG_COLD void copy_path_cfg(char *dst, size_t dst_sz, const char *val) {
    (void)cleft_resolve_tilde_path(val, NULL, false, dst, dst_sz);
}


static CLEFT_CFG_COLD void mark_complex_if(cleft_config *cfg, cleft_config_extra *extra) {
    cfg->has_include_if = true;
    if (extra != NULL) {
        extra->has_onbranch_include = true;
    }
}

static CLEFT_CFG_COLD bool onbranch_pattern_matches(const char *pattern, const char *branch) {
    if (branch == NULL || branch[0] == '\0' || pattern == NULL || pattern[0] == '\0') {
        return false;
    }
    size_t plen = strlen(pattern);
    char pat[CLEFT_PATH_MAX];
    if (pattern[plen - 1] == '/') {
        if (plen + 3 > sizeof(pat)) {
            return false;
        }
        memcpy(pat, pattern, plen);
        memcpy(pat + plen, "**", 3);
        pattern = pat;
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
    char gd_lo[CLEFT_PATH_MAX];
    const char *gd_target = git_dir;
    if (pattern[0] == '.' && pattern[1] == '/') {
        if (base_file == NULL || base_file[0] == '\0' ||
            cleft_path_realpath(base_file, gd_lo, sizeof(gd_lo)) != CLEFT_OK ||
            cleft_path_dirname(gd_lo, gd_lo, sizeof(gd_lo)) != CLEFT_OK) {
            return false;
        }
        size_t blen = cleft_path_trim_len(gd_lo);
        gd_lo[blen] = '\0';
        bool root_bd = blen == 1 && gd_lo[0] == '/';
        if (root_bd ? git_dir[0] != '/'
                    : (strlen(git_dir) <= blen || git_dir[blen] != '/' ||
                       !(icase ? cleft_str_eq_ci_n(git_dir, blen, gd_lo)
                               : memcmp(git_dir, gd_lo, blen) == 0))) {
            return false;
        }
        gd_target = git_dir + blen + (size_t)!root_bd;
        if (pattern[2] == '\0') {
            return true;
        }
        cleft_copy_cstr(expanded, sizeof(expanded), pattern + 2);
    } else if (pattern[0] == '~' && pattern[1] == '/') {
        const char *home = getenv("HOME");
        if (home == NULL || home[0] == '\0' || cleft_path_join(expanded, sizeof(expanded), home, pattern + 2) != CLEFT_OK) {
            return false;
        }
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
    const char *gd_cmp = gd_target;
    if (icase) {
        cleft_copy_cstr(gd_lo, sizeof(gd_lo), gd_target);
        cleft_ascii_tolower_buf(expanded, elen);
        cleft_ascii_tolower_buf(gd_lo, strlen(gd_lo));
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
    uint8_t kind;
} cfg_key_ent;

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
                   !cleft_path_is_abs_or_tilde(val);
    static const char *const k_secs[12] = {
        "include", "includeif", "hook", "remote",
        "core", "extensions", "worktree", "index",
        "cleft", "branch", "checkout", "attr"
    };
    int sec = cleft_str_index(section, k_secs, 12, true);
    if (sec < 0 || (sec >= 4 && subsection != NULL && *subsection != '\0')) {
        return;
    }
    if (sec <= 1) {
        bool do_inc = sec == 0;
        size_t sub_len = subsection != NULL ? strlen(subsection) : 0;
        if (sec == 0) {
            if (rel_inc && cleft_str_eq_ci(key, "path")) {
                extra->has_worktree_rel_include = true;
            }
        } else if (sub_len >= CLEFT_PATH_MAX - 8 ||
                   cleft_has_complex_wildmatch(subsection, sub_len, false)) {
        complex_include_if:
            mark_complex_if(cfg, extra);
        } else if (sub_len > 0 && cleft_str_prefix_ci(subsection, "onbranch:")) {
            if (subsection[9] == '/') {
                goto complex_include_if;
            }
            if (extra != NULL) {
                extra->has_onbranch_include = true;
                if (rel_inc) {
                    extra->has_worktree_rel_include = true;
                }
            }
            do_inc = onbranch_pattern_matches(subsection + 9, ctx->target_branch);
        } else if (sub_len > 0 && cleft_str_prefix_ci(subsection, "gitdir") &&
                   (subsection[6] == ':' || cleft_str_prefix_ci(subsection + 6, "/i:"))) {
            bool icase = subsection[6] == '/';
            const char *gpat = subsection + (icase ? 9 : 7);
            const char *home = (gpat[0] == '~' && gpat[1] == '/') ? getenv("HOME") : NULL;
            size_t hlen = home != NULL ? strlen(home) : 0;
            if ((icase && strchr(gpat, '[') != NULL) ||
                (home != NULL && (hlen == 0 || home[hlen - 1] == '/' ||
                                  cleft_has_complex_wildmatch(home, hlen, icase)))) {
                goto complex_include_if;
            } else {
                if (extra != NULL) {
                    extra->has_gitdir_include = true;
                    if (rel_inc || (depth == 0 && ctx->in_worktree_cfg && gpat[0] == '.' && gpat[1] == '/')) {
                        extra->has_worktree_rel_include = true;
                    }
                }
                do_inc = gitdir_pattern_matches(base_file, gpat, ctx->git_dir, icase) ||
                         (ctx->logical_git_dir != NULL && ctx->logical_git_dir[0] != '\0' &&
                          gitdir_pattern_matches(base_file, gpat, ctx->logical_git_dir, icase));
            }
        } else {
            cfg->has_include_if = true;
        }
        if (do_inc && cleft_str_eq_ci(key, "path")) {
            include_config_path(base_file, val, ctx, depth);
        }
        return;
    }
    if (sec == 2) {
        cfg->has_config_hooks = true;
        return;
    }
    if (sec == 3) {
        if (cleft_str_eq_ci(key, "promisor") && cleft_config_parse_bool(val, false)) {
            cfg->has_promisor = true;
        } else if (extra != NULL && subsection != NULL && *subsection != '\0') {
            if (strchr(subsection, '/') != NULL) {
                extra->has_custom_fetch = true;
            } else if (cleft_str_eq_ci(key, "fetch") && val != NULL) {
                size_t rlen = strlen(subsection);
                if (!cleft_lines_contain(extra->configured_remotes, extra->configured_remotes_len, subsection, rlen)) {
                    if (extra->configured_remotes_len + rlen + 1 < sizeof(extra->configured_remotes)) {
                        memcpy(extra->configured_remotes + extra->configured_remotes_len, subsection, rlen);
                        extra->configured_remotes[extra->configured_remotes_len + rlen] = '\n';
                        extra->configured_remotes_len += rlen + 1;
                        extra->configured_remotes[extra->configured_remotes_len] = '\0';
                    } else {
                        extra->has_custom_fetch = true;
                    }
                }
                const char *fv = val[0] == '+' ? val + 1 : val;
                if (strncmp(fv, "refs/heads/*:refs/remotes/", 26) != 0 ||
                    strncmp(fv + 26, subsection, rlen) != 0 ||
                    strcmp(fv + 26 + rlen, "/*") != 0) {
                    extra->has_custom_fetch = true;
                }
            }
        }
        return;
    }
    static const cfg_key_ent k_keys[27] = {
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
        {"autoinclude", (uint16_t)offsetof(cleft_config, auto_include), 8, 2},
        {"hookspath", (uint16_t)offsetof(cleft_config, hooks_path), 4, 4},
        {"attributesfile", (uint16_t)offsetof(cleft_config, attributes_file), 4, 4},
        {"excludesfile", (uint16_t)offsetof(cleft_config, excludes_file), 4, 4},
        {"autocrlf", 0, 4, 5},
        {"eol", 0, 4, 6},
        {"logallrefupdates", 0, 4, 7},
        {"sharedrepository", 0, 4, 8},
        {"partialclone", 0, 5, 9},
        {"objectformat", 0, 5, 10},
        {"refstorage", 0, 5, 11},
        {"version", 0, 7, 12},
        {"autosetupmerge", 0, 9, 13},
        {"defaultremote", 0, 10, 14},
        {"tree", 0, 11, 15}
    };
    const cfg_key_ent *e = NULL;
    for (size_t i = 0; i < 27; i++) {
        if ((int)k_keys[i].sec == sec && cleft_str_eq_ci(key, k_keys[i].key)) {
            e = &k_keys[i];
            break;
        }
    }
    if (e == NULL) {
        return;
    }
    if (e->kind <= 2) {
        bool *dst = (bool *)((char *)cfg + e->off);
        *dst = parse_cfg_bool(val, e->kind == 2 ? *dst : (e->kind != 0), sec != 8 ? extra : NULL);
    } else if (e->kind == 3) {
        if (extra != NULL) {
            *(bool *)((char *)extra + e->off) = parse_cfg_bool(val, false, extra);
        }
    } else if (e->kind == 4) {
        if (val != NULL) {
            copy_path_cfg((char *)cfg + e->off, CLEFT_PATH_MAX, val);
        }
    } else if (e->kind == 5) {
        cfg->autocrlf = cfg_val_eq_ci(val, "input") || parse_cfg_bool(val, false, extra);
    } else if (e->kind == 6) {
        cfg->eol_crlf = cfg_val_eq_ci(val, "crlf");
    } else if (e->kind == 9) {
        cfg->has_promisor = true;
    } else if (e->kind == 10) {
        cfg->hash_alg = cfg_val_eq_ci(val, "sha256") ? CLEFT_HASH_SHA256 : CLEFT_HASH_SHA1;
    } else if (e->kind == 11) {
        cfg->has_reftable = cfg_val_eq_ci(val, "reftable");
    } else if (e->kind == 12 && val != NULL) {
        int iv = (int)strtol(val, NULL, 10);
        if (iv >= 2 && iv <= 4) {
            cfg->index_version = iv;
            cfg->index_version_explicit = true;
        }
    } else if (extra != NULL) {
        if (e->kind == 7) {
            extra->log_all_ref_updates_explicit = true;
            extra->log_all_ref_updates = cfg_val_eq_ci(val, "always") || parse_cfg_bool(val, true, extra);
        } else if (e->kind == 8) {
            extra->shared_repository = !cfg_val_eq_ci(val, "umask") && cleft_config_parse_bool(val, true);
        } else if (e->kind == 13) {
            static const char *const k_asm[3] = {"always", "simple", "inherit"};
            int ai = val != NULL ? cleft_str_index(val, k_asm, 3, true) : -1;
            extra->auto_setup_merge = ai >= 0 ? (cleft_auto_setup_merge)(CLEFT_ASM_ALWAYS + ai)
                : (parse_cfg_bool(val, true, extra) ? CLEFT_ASM_TRUE : CLEFT_ASM_FALSE);
        } else if (e->kind == 14 && val != NULL) {
            cleft_copy_cstr(extra->default_remote, sizeof(extra->default_remote), val);
        } else if (e->kind == 15) {
            extra->has_attr_tree = val != NULL && val[0] != '\0';
        }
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
    char *copy = cleft_strdup_n(key_part, key_len);
    if (copy == NULL) {
        return;
    }
    size_t f = (size_t)(first_dot - key_part);
    size_t l = (size_t)(last_dot - key_part);
    copy[f] = '\0';
    copy[l] = '\0';
    apply_config_kv(ctx, base_file, 0, copy, l > f ? copy + f + 1 : "", copy + l + 1, val_part);
    free(copy);
}

static CLEFT_CFG_COLD size_t cfg_skip_eol(const uint8_t *raw, size_t i, size_t len) {
    while (i < len && raw[i] != '\n') {
        i++;
    }
    return i;
}

static CLEFT_CFG_COLD size_t cfg_skip_hws(const uint8_t *raw, size_t i, size_t len) {
    while (i < len && (raw[i] == ' ' || raw[i] == '\t')) {
        i++;
    }
    return i;
}

static CLEFT_CFG_COLD void parse_config_file(const char *path, cfg_parse_ctx *ctx, int depth) {
    if (path == NULL || path[0] == '\0') {
        return;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(path, &raw, &len) != CLEFT_OK) {
        return;
    }
    char section[128] = {0};
    cleft_buf sub;
    cleft_buf_init(&sub);
    cleft_buf val;
    cleft_buf_init(&val);
    size_t i = (len >= 3 && memcmp(raw, "\xef\xbb\xbf", 3) == 0) ? 3 : 0;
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
            cleft_buf_reset(&sub);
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
                while (i < len && raw[i] != '"' && raw[i] != '\n') {
                    if (raw[i] == '\\' && i + 1 < len) {
                        i++;
                    }
                    if (cleft_buf_append_ch(&sub, (char)raw[i]) != CLEFT_OK) {
                        mark_complex_if(ctx->cfg, ctx->extra);
                    }
                    i++;
                }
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
        cleft_buf_reset(&val);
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
                char ch = (char)raw[i++];
                if (ch == '\\' && i < len) {
                    char next = (char)raw[i++];
                    if (next == '\r' || next == '\n') {
                        if (next == '\r' && i < len && raw[i] == '\n') {
                            i++;
                        }
                        continue;
                    }
                    const char *ep = strchr("ntb", next);
                    ch = ep != NULL ? "\n\t\b"[ep - "ntb"] : next;
                } else if (ch == '\r') {
                    continue;
                }
                (void)cleft_buf_append_ch(&val, ch);
            }
            while (!in_quote && val.len > 0 && (val.data[val.len - 1] == ' ' || val.data[val.len - 1] == '\t')) {
                val.data[--val.len] = '\0';
            }
        } else {
            i = cfg_skip_eol(raw, i, len);
        }
        if (section[0] != '\0' && kl > 0) {
            apply_config_kv(ctx, path, depth, section, sub.data != NULL ? sub.data : "", key, has_eq ? (val.data != NULL ? val.data : "") : NULL);
        }
    }
    cleft_buf_free(&sub);
    cleft_buf_free(&val);
    free(raw);
}

static CLEFT_CFG_COLD void apply_config_parameters(const char *params, cfg_parse_ctx *ctx) {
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
            const char *eq = eq_pos != SIZE_MAX ? tok.data + eq_pos : memchr(tok.data, '=', tok.len);
            apply_dotted_kv(ctx, NULL, tok.data, eq != NULL ? (size_t)(eq - tok.data) : tok.len, eq != NULL ? eq + 1 : NULL);
        }
        cleft_buf_free(&tok);
    }
}

static CLEFT_CFG_COLD int load_config_via_git(const char *worktree_dir, cfg_parse_ctx *ctx) {
    cleft_buf out;
    cleft_buf_init(&out);
    const char *argv_full[] = {"config", "--null", "--list", NULL};
    int rc = cleft_run_git(worktree_dir, argv_full, &out, NULL, NULL, 0);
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
        apply_dotted_kv(ctx, NULL, rec, nl != NULL ? (size_t)(nl - rec) : rlen, nl != NULL ? nl + 1 : NULL);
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
    char tmp_path[CLEFT_PATH_MAX];
    logical_git_dir[0] = '\0';
    if (!custom_target && worktree_dir != NULL && match_git_dir != NULL) {
        const char *pwd = getenv("PWD");
        struct stat st_p;
        struct stat st_c;
        if (pwd != NULL && pwd[0] == '/' && getcwd(tmp_path, sizeof(tmp_path)) != NULL &&
            strcmp(pwd, tmp_path) != 0 && stat(pwd, &st_p) == 0 && stat(tmp_path, &st_c) == 0 &&
            st_p.st_dev == st_c.st_dev && st_p.st_ino == st_c.st_ino) {
            size_t wt_len = strlen(worktree_dir);
            if (wt_len > 0 && strcmp(tmp_path, worktree_dir) == 0 &&
                strncmp(match_git_dir, worktree_dir, wt_len) == 0 &&
                (match_git_dir[wt_len] == '\0' || match_git_dir[wt_len] == '/')) {
                if (snprintf(logical_git_dir, sizeof(logical_git_dir), "%s%s", pwd, match_git_dir + wt_len) >= (int)sizeof(logical_git_dir)) {
                    logical_git_dir[0] = '\0';
                }
            }
        }
    }
    cfg_parse_ctx ctx = {cfg, extra, match_git_dir, logical_git_dir, target_branch, false};

    const char *nosystem = cleft_getenv_nonempty("GIT_CONFIG_NOSYSTEM");
    if (nosystem == NULL || !cleft_config_parse_bool(nosystem, false)) {
        const char *sys_override = getenv("GIT_CONFIG_SYSTEM");
        parse_config_file(sys_override != NULL ? sys_override : "/etc/gitconfig", &ctx, 0);
    }

    const char *global_override = getenv("GIT_CONFIG_GLOBAL");
    if (global_override != NULL) {
        parse_config_file(global_override, &ctx, 0);
    } else {
        if (cleft_xdg_git_path("config", tmp_path, sizeof(tmp_path))) {
            parse_config_file(tmp_path, &ctx, 0);
        }
        parse_joined_config_file(getenv("HOME"), ".gitconfig", &ctx);
    }
    parse_joined_config_file(common_dir, "config", &ctx);
    if (cfg->worktree_config) {
        ctx.in_worktree_cfg = true;
        parse_joined_config_file(config_git_dir, "config.worktree", &ctx);
        ctx.in_worktree_cfg = false;
    }
    const char *cnt_s = cleft_getenv_nonempty("GIT_CONFIG_COUNT");
    if (cnt_s != NULL) {
        char *endp = NULL;
        long cnt = strtol(cnt_s, &endp, 10);
        if (endp != NULL && *endp == '\0' && cnt > 0 && cnt <= 4096) {
            for (long idx = 0; idx < cnt; idx++) {
                char envk[48];
                snprintf(envk, sizeof(envk), "GIT_CONFIG_%s_%ld", "KEY", idx);
                const char *k = cleft_getenv_nonempty(envk);
                if (k != NULL) {
                    snprintf(envk, sizeof(envk), "GIT_CONFIG_%s_%ld", "VALUE", idx);
                    apply_dotted_kv(&ctx, NULL, k, strlen(k), getenv(envk));
                }
            }
        }
    }
    const char *cfg_params = cleft_getenv_nonempty("GIT_CONFIG_PARAMETERS");
    if (cfg_params != NULL) {
        apply_config_parameters(cfg_params, &ctx);
    }
    if (cfg->has_include_if && worktree_dir != NULL && !custom_target &&
        !(extra != NULL && extra->has_onbranch_include)) {
        (void)load_config_via_git(worktree_dir, &ctx);
    }
    struct stat rst;
    if (!cfg->has_reftable && cleft_joined_stat(common_dir, "reftable", &rst, true) && S_ISDIR(rst.st_mode)) {
        cfg->has_reftable = true;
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
