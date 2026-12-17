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

CLEFT_CFG_COLD void cleft_config_init(cleft_config *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->index_version = 4;
    cfg->file_mode = true;
    cfg->trust_ctime = true;
    cfg->symlinks = true;
    cfg->auto_include = true;
    cfg->hash_alg = CLEFT_HASH_SHA1;
}

static CLEFT_CFG_COLD void reset_cfg_state(cleft_config *cfg, cleft_config_extra *extra) {
    cleft_config_init(cfg);
    if (extra != NULL) {
        memset(extra, 0, sizeof(*extra));
    }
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

static CLEFT_CFG_COLD void mark_complex_if(cleft_config *cfg, cleft_config_extra *extra) {
    cfg->has_include_if = true;
    if (extra != NULL) {
        extra->has_onbranch_include = true;
    }
}

static CLEFT_CFG_COLD __attribute__((noinline)) bool match_dir_glob(const char *pattern, const char *target, bool icase) {
    if (target == NULL || target[0] == '\0' || pattern == NULL || pattern[0] == '\0') {
        return false;
    }
    size_t plen = strlen(pattern);
    if (plen + 3 > CLEFT_PATH_MAX) {
        return false;
    }
    if (!icase && pattern[plen - 1] != '/') {
        return cleft_gitignore_match_path(pattern, target, true, false, false);
    }
    size_t tlen = strlen(target);
    char *mem = malloc(plen + tlen + 4);
    if (mem == NULL) {
        return false;
    }
    memcpy(mem, pattern, plen + 1);
    if (mem[plen - 1] == '/') {
        memcpy(mem + plen, "**", 3);
        plen += 2;
    }
    char *tbuf = mem + plen + 1;
    memcpy(tbuf, target, tlen + 1);
    if (icase) {
        cleft_ascii_tolower_buf(mem, plen);
        cleft_ascii_tolower_buf(tbuf, tlen);
    }
    bool ok = cleft_gitignore_match_path(mem, tbuf, true, false, false);
    free(mem);
    return ok;
}

static CLEFT_CFG_COLD __attribute__((noinline)) bool gitdir_pattern_matches(
    const char *base_file,
    const char *pattern,
    const cfg_parse_ctx *ctx,
    bool icase
) {
    if (pattern == NULL || pattern[0] == '\0') {
        return false;
    }
    char *buf = malloc(CLEFT_PATH_MAX);
    if (buf == NULL) {
        return false;
    }
    bool ok = false;
    if (pattern[0] == '.' && pattern[1] == '/') {
        if (base_file == NULL || base_file[0] == '\0' ||
            cleft_path_realpath(base_file, buf, CLEFT_PATH_MAX) != CLEFT_OK ||
            cleft_path_dirname(buf, buf, CLEFT_PATH_MAX) != CLEFT_OK) {
            goto done;
        }
        size_t blen = cleft_path_trim_len(buf);
        buf[blen] = '\0';
        bool root_bd = blen == 1 && buf[0] == '/';
        for (int k = 0; k < 2 && !ok; k++) {
            const char *gd = k == 0 ? ctx->git_dir : ctx->logical_git_dir;
            if (gd == NULL || gd[0] == '\0') {
                continue;
            }
            if (root_bd ? gd[0] != '/'
                        : (strlen(gd) <= blen || gd[blen] != '/' ||
                           !(icase ? cleft_str_eq_ci_n(gd, blen, buf)
                                   : memcmp(gd, buf, blen) == 0))) {
                continue;
            }
            ok = pattern[2] == '\0' || match_dir_glob(pattern + 2, gd + blen + (size_t)!root_bd, icase);
        }
        goto done;
    }
    if (pattern[0] == '/' || (pattern[0] == '~' && pattern[1] == '/')) {
        if (!cleft_resolve_tilde_path(pattern, NULL, true, buf, CLEFT_PATH_MAX)) {
            goto done;
        }
    } else {
        snprintf(buf, CLEFT_PATH_MAX, "**/%s", pattern);
    }
    for (int k = 0; k < 2 && !ok; k++) {
        ok = match_dir_glob(buf, k == 0 ? ctx->git_dir : ctx->logical_git_dir, icase);
    }
done:
    free(buf);
    return ok;
}

static void parse_config_file(const char *path, cfg_parse_ctx *ctx, int depth);

static CLEFT_CFG_COLD void include_config_path(const char *base_file, const char *val, cfg_parse_ctx *ctx, int depth) {
    if (val == NULL || val[0] == '\0' || depth >= 10) {
        return;
    }
    char (*p)[CLEFT_PATH_MAX] = malloc(2 * sizeof(*p));
    if (p == NULL) {
        return;
    }
    const char *bd = (base_file != NULL && base_file[0] != '\0' &&
                      cleft_path_dirname(base_file, p[0], CLEFT_PATH_MAX) == CLEFT_OK)
        ? p[0] : NULL;
    (void)cleft_resolve_tilde_path(val, bd, false, p[1], CLEFT_PATH_MAX);
    parse_config_file(p[1], ctx, depth + 1);
    free(p);
}

typedef struct {
    const char *key;
    const char *lit;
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
    if (cleft_str_eq_ci(section, "filter") &&
        (cleft_str_eq_ci(key, "clean") || cleft_str_eq_ci(key, "smudge") || cleft_str_eq_ci(key, "process")) &&
        val != NULL && *val != '\0') {
        cfg->has_content_filter = true;
        return;
    }
    static const char *const k_secs[12] = {
        "include", "includeif", "hook", "remote",
        "core", "extensions", "worktree", "index",
        "cleft", "branch", "checkout", "attr"
    };
    int sec = cleft_str_index(section, k_secs, 12, true);
    if (sec < 0 || (sec >= 4 && *subsection != '\0')) {
        return;
    }
    if (sec <= 1) {
        bool rel_inc = depth == 0 && ctx->in_worktree_cfg && extra != NULL && val != NULL && val[0] != '\0' &&
                       !cleft_path_is_abs_or_tilde(val);
        bool is_path = cleft_str_eq_ci(key, "path");
        bool do_inc = sec == 0;
        size_t sub_len = strlen(subsection);
        if (sec == 0) {
            if (rel_inc && is_path) {
                extra->has_worktree_rel_include = true;
            }
        } else if (sub_len >= CLEFT_PATH_MAX - 8 ||
                   cleft_has_complex_wildmatch(subsection, sub_len, false)) {
        complex_include_if:
            mark_complex_if(cfg, extra);
        } else if (cleft_str_prefix_ci(subsection, "onbranch:")) {
            if (subsection[9] == '/') {
                goto complex_include_if;
            }
            if (extra != NULL) {
                extra->has_onbranch_include = true;
                if (rel_inc) {
                    extra->has_worktree_rel_include = true;
                }
            }
            do_inc = match_dir_glob(subsection + 9, ctx->target_branch, false);
        } else if (cleft_str_prefix_ci(subsection, "gitdir") &&
                   (subsection[6] == ':' || cleft_str_prefix_ci(subsection + 6, "/i:"))) {
            bool icase = subsection[6] == '/';
            const char *gpat = subsection + (icase ? 9 : 7);
            const char *home = (gpat[0] == '~' && gpat[1] == '/') ? getenv("HOME") : NULL;
            size_t hlen = home != NULL ? strlen(home) : 0;
            if ((icase && strchr(gpat, '[') != NULL) ||
                (home != NULL && (hlen == 0 || home[hlen - 1] == '/' ||
                                  cleft_has_complex_wildmatch(home, hlen, icase)))) {
                goto complex_include_if;
            }
            if (extra != NULL) {
                extra->has_gitdir_include = true;
                if (rel_inc || (depth == 0 && ctx->in_worktree_cfg && gpat[0] == '.' && gpat[1] == '/')) {
                    extra->has_worktree_rel_include = true;
                }
            }
            do_inc = gitdir_pattern_matches(base_file, gpat, ctx, icase);
        } else {
            cfg->has_include_if = true;
        }
        if (do_inc && is_path) {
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
        } else if (extra != NULL && *subsection != '\0') {
            if (strchr(subsection, '/') != NULL) {
                extra->has_custom_fetch = true;
            } else if (cleft_str_eq_ci(key, "fetch") && val != NULL) {
                size_t rlen = strlen(subsection);
                size_t cl = extra->configured_remotes_len;
                if (!cleft_lines_contain(extra->configured_remotes, cl, subsection, rlen)) {
                    if (cl + rlen + 1 < sizeof(extra->configured_remotes)) {
                        char *cr = extra->configured_remotes + cl;
                        memcpy(cr, subsection, rlen);
                        cr[rlen] = '\n';
                        cr[rlen + 1] = '\0';
                        extra->configured_remotes_len = cl + rlen + 1;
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
    static const cfg_key_ent k_keys[] = {
        {"worktree", NULL, (uint16_t)offsetof(cleft_config_extra, has_worktree), 4, 0x85},
        {"bare", NULL, (uint16_t)offsetof(cleft_config, is_bare), 4, 2},
        {"ignorecase", NULL, (uint16_t)offsetof(cleft_config, ignore_case), 4, 2},
        {"filemode", NULL, (uint16_t)offsetof(cleft_config, file_mode), 4, 2},
        {"trustctime", NULL, (uint16_t)offsetof(cleft_config, trust_ctime), 4, 2},
        {"symlinks", NULL, (uint16_t)offsetof(cleft_config, symlinks), 4, 2},
        {"sparsecheckout", NULL, (uint16_t)offsetof(cleft_config, sparse_checkout), 4, 2},
        {"sparsecheckoutcone", NULL, (uint16_t)offsetof(cleft_config, sparse_checkout_cone), 4, 2},
        {"fsmonitor", NULL, (uint16_t)offsetof(cleft_config, has_fsmonitor), 4, 1},
        {"ignorestat", NULL, (uint16_t)offsetof(cleft_config_extra, ignore_stat), 4, 0x80},
        {"worktreeconfig", NULL, (uint16_t)offsetof(cleft_config, worktree_config), 5, 0},
        {"userelativepaths", NULL, (uint16_t)offsetof(cleft_config, relative_worktrees), 6, 0},
        {"guessremote", NULL, (uint16_t)offsetof(cleft_config_extra, guess_remote), 6, 0x80},
        {"autoinclude", NULL, (uint16_t)offsetof(cleft_config, auto_include), 8, 0x22},
        {"hookspath", NULL, (uint16_t)offsetof(cleft_config, hooks_path), 4, 3},
        {"attributesfile", NULL, (uint16_t)offsetof(cleft_config, attributes_file), 4, 3},
        {"excludesfile", NULL, (uint16_t)offsetof(cleft_config, excludes_file), 4, 3},
        {"autocrlf", "input", (uint16_t)offsetof(cleft_config, autocrlf), 4, 11},
        {"eol", "crlf", (uint16_t)offsetof(cleft_config, eol_crlf), 4, 4},
        {"logallrefupdates", "always", (uint16_t)offsetof(cleft_config_extra, log_all_ref_updates), 4, 0xc1},
        {"sharedrepository", "umask", (uint16_t)offsetof(cleft_config_extra, shared_repository), 4, 0xa1},
        {"partialclone", NULL, (uint16_t)offsetof(cleft_config, has_promisor), 5, 5},
        {"objectformat", "sha256", 0, 5, 6},
        {"refstorage", "reftable", (uint16_t)offsetof(cleft_config, has_reftable), 5, 4},
        {"version", NULL, 0, 7, 7},
        {"autosetupmerge", NULL, 0, 9, 0x88},
        {"defaultremote", NULL, 0, 10, 0x89},
        {"tree", NULL, (uint16_t)offsetof(cleft_config_extra, has_attr_tree), 11, 0x8a}
    };
    const cfg_key_ent *e = NULL;
    for (size_t i = 0; i < sizeof(k_keys) / sizeof(*k_keys); i++) {
        if ((int)k_keys[i].sec == sec && cleft_str_eq_ci(key, k_keys[i].key)) {
            e = &k_keys[i];
            break;
        }
    }
    if (e == NULL) {
        return;
    }
    bool to_extra = (e->kind & 0x80u) != 0u;
    if (to_extra && extra == NULL) {
        return;
    }
    char *dst = (char *)(to_extra ? (void *)extra : (void *)cfg) + e->off;
    uint8_t kind = (uint8_t)(e->kind & 0x1fu);
    if (kind <= 2) {
        bool *bd = (bool *)dst;
        bool no_err = (e->kind & 0x20u) != 0u;
        bool match = e->lit != NULL && cfg_val_eq_ci(val, e->lit);
        if ((e->kind & 0x40u) != 0u) {
            extra->log_all_ref_updates_explicit = true;
        }
        *bd = match ? !(no_err && e->lit != NULL)
            : parse_cfg_bool(val, kind == 2 ? *bd : (kind != 0), no_err ? NULL : extra);
    } else if (kind == 3) {
        if (val != NULL) {
            (void)cleft_resolve_tilde_path(val, NULL, false, dst, CLEFT_PATH_MAX);
        }
    } else if (kind == 4) {
        *(bool *)dst = cfg_val_eq_ci(val, e->lit);
    } else if (kind == 5) {
        *(bool *)dst = true;
    } else if (kind == 6) {
        cfg->hash_alg = cfg_val_eq_ci(val, e->lit) ? CLEFT_HASH_SHA256 : CLEFT_HASH_SHA1;
    } else if (kind == 7) {
        if (val != NULL) {
            int iv = (int)strtol(val, NULL, 10);
            if (iv >= 2 && iv <= 4) {
                cfg->index_version = iv;
                cfg->index_version_explicit = true;
            }
        }
    } else if (kind == 8) {
        static const char *const k_asm[3] = {"always", "simple", "inherit"};
        int ai = val != NULL ? cleft_str_index(val, k_asm, 3, true) : -1;
        extra->auto_setup_merge = ai >= 0 ? (cleft_auto_setup_merge)(CLEFT_ASM_ALWAYS + ai)
            : (parse_cfg_bool(val, true, extra) ? CLEFT_ASM_TRUE : CLEFT_ASM_FALSE);
    } else if (kind == 9) {
        if (val != NULL) {
            cleft_copy_cstr(extra->default_remote, sizeof(extra->default_remote), val);
        }
    } else if (kind == 10) {
        *(bool *)dst = val != NULL && val[0] != '\0';
    } else if (kind == 11) {
        cfg->autocrlf_input = cfg_val_eq_ci(val, e->lit);
        cfg->autocrlf = !cfg->autocrlf_input && parse_cfg_bool(val, false, extra);
    }
}

static CLEFT_CFG_COLD void apply_dotted_kv(
    cfg_parse_ctx *ctx,
    const char *key_part,
    size_t key_len,
    const char *val_part
) {
    const char *first_dot = memchr(key_part, '.', key_len);
    if (first_dot == NULL) {
        return;
    }
    char *copy = cleft_strdup_n(key_part, key_len);
    if (copy == NULL) {
        return;
    }
    char *fd = copy + (first_dot - key_part);
    char *ld = strrchr(fd, '.');
    *fd = '\0';
    *ld = '\0';
    apply_config_kv(ctx, NULL, 0, copy, ld > fd ? fd + 1 : "", ld + 1, val_part);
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
            while (i < len && raw[i] != ']' && raw[i] != '\n') i++;
            if (i < len) i++;
            continue;
        }
        char key[128];
        size_t kl = 0;
        while (i < len && raw[i] != '=' && raw[i] != '\n' && raw[i] != '#' && raw[i] != ';') {
            if (raw[i] != ' ' && raw[i] != '\t' && raw[i] != '\r' && kl + 1 < sizeof(key)) {
                key[kl++] = (char)raw[i];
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
    cleft_buf tok;
    cleft_buf_init(&tok);
    const char *p = params;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        cleft_buf_reset(&tok);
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
                continue;
            }
            char ch;
            if (*p == '\\' && p[1] != '\0') {
                ch = p[1];
                p += 2;
            } else {
                if (*p == '=' && eq_pos == SIZE_MAX) {
                    eq_pos = tok.len;
                }
                ch = *p++;
            }
            (void)cleft_buf_append_ch(&tok, ch);
        }
        if (tok.len > 0) {
            if (eq_pos == SIZE_MAX) {
                apply_dotted_kv(ctx, tok.data, tok.len, NULL);
            } else {
                apply_dotted_kv(ctx, tok.data, eq_pos, tok.data + eq_pos + 1);
            }
        }
    }
    cleft_buf_free(&tok);
}

static CLEFT_CFG_COLD void load_config_via_git(const char *worktree_dir, cfg_parse_ctx *ctx) {
    cleft_buf out;
    cleft_buf_init(&out);
    static const char *const argv_full[] = {"config", "--null", "--list", NULL};
    if (cleft_run_git_capture(worktree_dir, argv_full, false, &out) == 0) {
        reset_cfg_state(ctx->cfg, ctx->extra);
        size_t pos = 0;
        while (pos < out.len) {
            const char *rec = out.data + pos;
            size_t rlen = strlen(rec);
            pos += rlen + 1;
            const char *nl = memchr(rec, '\n', rlen);
            apply_dotted_kv(ctx, rec, nl != NULL ? (size_t)(nl - rec) : rlen, nl != NULL ? nl + 1 : NULL);
        }
    }
    cleft_buf_free(&out);
}

static CLEFT_CFG_COLD __attribute__((noinline)) void parse_joined_config_file(const char *dir, const char *rel, cfg_parse_ctx *ctx) {
    if (dir != NULL && dir[0] != '\0') {
        char *path = cleft_path_join_alloc(dir, rel);
        if (path != NULL) {
            parse_config_file(path, ctx, 0);
            free(path);
        }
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
    reset_cfg_state(cfg, extra);
    bool custom_target = config_git_dir != NULL && match_git_dir != NULL && strcmp(config_git_dir, match_git_dir) != 0;
    char (*pbuf)[CLEFT_PATH_MAX] = malloc(2 * sizeof(*pbuf));
    if (pbuf == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    char *logical_git_dir = pbuf[0];
    char *tmp_path = pbuf[1];
    logical_git_dir[0] = '\0';
    if (!custom_target && worktree_dir != NULL && match_git_dir != NULL) {
        const char *pwd = getenv("PWD");
        struct stat st_p;
        struct stat st_c;
        if (pwd != NULL && pwd[0] == '/' && getcwd(tmp_path, CLEFT_PATH_MAX) != NULL &&
            strcmp(pwd, tmp_path) != 0 && stat(pwd, &st_p) == 0 && stat(tmp_path, &st_c) == 0 &&
            st_p.st_dev == st_c.st_dev && st_p.st_ino == st_c.st_ino) {
            if (worktree_dir[0] != '\0' && strcmp(tmp_path, worktree_dir) == 0 &&
                cleft_path_is_within(worktree_dir, match_git_dir)) {
                if (snprintf(logical_git_dir, CLEFT_PATH_MAX, "%s%s", pwd, match_git_dir + strlen(worktree_dir)) >= CLEFT_PATH_MAX) {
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
        if (cleft_xdg_git_path("config", tmp_path, CLEFT_PATH_MAX)) {
            parse_config_file(tmp_path, &ctx, 0);
        }
        parse_joined_config_file(getenv("HOME"), ".gitconfig", &ctx);
    }
    parse_joined_config_file(common_dir, "config", &ctx);
    bool common_bare = cfg->is_bare;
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
                snprintf(tmp_path, 48, "GIT_CONFIG_%s_%ld", "KEY", idx);
                const char *k = cleft_getenv_nonempty(tmp_path);
                if (k != NULL) {
                    snprintf(tmp_path, 48, "GIT_CONFIG_%s_%ld", "VALUE", idx);
                    apply_dotted_kv(&ctx, k, strlen(k), getenv(tmp_path));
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
        load_config_via_git(worktree_dir, &ctx);
    }
    if (extra) extra->common_bare = common_bare;
    struct stat st_r;
    if (!cfg->has_reftable && cleft_joined_stat(common_dir, "reftable", &st_r, true) && S_ISDIR(st_r.st_mode)) {
        cfg->has_reftable = true;
    }
    free(pbuf);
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

CLEFT_CFG_COLD int cleft_config_load(const char *git_dir, const char *common_dir, const char *worktree_dir, cleft_config *cfg) {
    return cleft_config_load_ex(git_dir, common_dir, worktree_dir, NULL, cfg, NULL);
}
