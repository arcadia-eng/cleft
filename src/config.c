#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "config.h"
#include "util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static bool parse_bool_val(const char *v, bool fallback) {
    if (v == NULL || *v == '\0') {
        return true;
    }
    if (str_eq_ci(v, "true") || str_eq_ci(v, "yes") || str_eq_ci(v, "on") || strcmp(v, "1") == 0) {
        return true;
    }
    if (str_eq_ci(v, "false") || str_eq_ci(v, "no") || str_eq_ci(v, "off") || strcmp(v, "0") == 0) {
        return false;
    }
    return fallback;
}

static void copy_path_cfg(char *dst, size_t dst_sz, const char *val) {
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

static void apply_config_kv(cleft_config *cfg, const char *section, const char *subsection, const char *key, const char *val) {
    if (str_eq_ci(section, "include") || str_eq_ci(section, "includeif")) {
        cfg->has_include_if = true;
        return;
    }
    if (str_eq_ci(section, "hook")) {
        cfg->has_config_hooks = true;
        return;
    }
    if (str_eq_ci(section, "remote") && str_eq_ci(key, "promisor") && parse_bool_val(val, false)) {
        cfg->has_promisor = true;
        return;
    }
    if (subsection != NULL && *subsection != '\0') {
        return;
    }
    if (str_eq_ci(section, "index")) {
        if (str_eq_ci(key, "version")) {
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
            cfg->autocrlf = str_eq_ci(val, "true") || str_eq_ci(val, "input");
        } else if (str_eq_ci(key, "eol")) {
            cfg->eol_crlf = str_eq_ci(val, "crlf");
        } else if (str_eq_ci(key, "sparsecheckout")) {
            cfg->sparse_checkout = parse_bool_val(val, cfg->sparse_checkout);
        } else if (str_eq_ci(key, "sparsecheckoutcone")) {
            cfg->sparse_checkout_cone = parse_bool_val(val, cfg->sparse_checkout_cone);
        } else if (str_eq_ci(key, "hookspath")) {
            copy_path_cfg(cfg->hooks_path, sizeof(cfg->hooks_path), val);
        } else if (str_eq_ci(key, "attributesfile")) {
            copy_path_cfg(cfg->attributes_file, sizeof(cfg->attributes_file), val);
        } else if (str_eq_ci(key, "excludesfile")) {
            copy_path_cfg(cfg->excludes_file, sizeof(cfg->excludes_file), val);
        } else if (str_eq_ci(key, "fsmonitor")) {
            cfg->has_fsmonitor = !str_eq_ci(val, "false") && strcmp(val, "0") != 0 && *val != '\0';
        }
        return;
    }
    if (str_eq_ci(section, "extensions")) {
        if (str_eq_ci(key, "partialclone")) {
            cfg->has_promisor = true;
        } else if (str_eq_ci(key, "objectformat")) {
            if (str_eq_ci(val, "sha256")) {
                cfg->hash_alg = CLEFT_HASH_SHA256;
            } else {
                cfg->hash_alg = CLEFT_HASH_SHA1;
            }
        } else if (str_eq_ci(key, "worktreeconfig")) {
            cfg->worktree_config = parse_bool_val(val, false);
        } else if (str_eq_ci(key, "refstorage")) {
            cfg->has_reftable = str_eq_ci(val, "reftable");
        }
        return;
    }
    if (str_eq_ci(section, "worktree")) {
        if (str_eq_ci(key, "userelativepaths")) {
            cfg->relative_worktrees = parse_bool_val(val, false);
        }
        return;
    }
}

static void parse_config_file(const char *path, cleft_config *cfg) {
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
        if (i < len && raw[i] == '=') {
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
                    i++;
                    char esc = (char)raw[i];
                    if (esc == '\n') {
                        i++;
                        continue;
                    }
                    char mapped = esc;
                    if (esc == 'n') {
                        mapped = '\n';
                    } else if (esc == 't') {
                        mapped = '\t';
                    } else if (esc == 'b') {
                        mapped = '\b';
                    }
                    if (vl + 1 < sizeof(val)) {
                        val[vl++] = mapped;
                    }
                    i++;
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
            apply_config_kv(cfg, section, subsection, key, val);
        }
    }
    free(raw);
}

static int load_config_via_git(const char *worktree_dir, cleft_config *cfg) {
    cleft_buf out;
    cleft_buf_init(&out);
    const char *argv[] = {"config", "--null", "--list", NULL};
    int rc = cleft_run_git(worktree_dir, argv, &out, NULL, NULL, 0);
    if (rc != 0) {
        cleft_buf_free(&out);
        return CLEFT_ERR_GENERIC;
    }
    cleft_config_init(cfg);
    size_t pos = 0;
    while (pos < out.len) {
        const char *rec = out.data + pos;
        size_t rlen = strlen(rec);
        pos += rlen + 1;
        const char *nl = memchr(rec, '\n', rlen);
        const char *key_part = rec;
        size_t key_len = nl != NULL ? (size_t)(nl - rec) : rlen;
        const char *val_part = nl != NULL ? nl + 1 : "";
        const char *first_dot = memchr(key_part, '.', key_len);
        if (first_dot == NULL) {
            continue;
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
        apply_config_kv(cfg, section, subsection, key, val_part);
    }
    cleft_buf_free(&out);
    return CLEFT_OK;
}

int cleft_config_load(const char *git_dir, const char *common_dir, const char *worktree_dir, cleft_config *cfg) {
    cleft_config_init(cfg);
    const char *home = getenv("HOME");
    const char *xdg = getenv("XDG_CONFIG_HOME");
    char path[CLEFT_PATH_MAX];
    if (xdg != NULL && xdg[0] != '\0') {
        if (cleft_path_join(path, sizeof(path), xdg, "git/config") == CLEFT_OK) {
            parse_config_file(path, cfg);
        }
    } else if (home != NULL && home[0] != '\0') {
        if (cleft_path_join(path, sizeof(path), home, ".config/git/config") == CLEFT_OK) {
            parse_config_file(path, cfg);
        }
    }
    if (home != NULL && home[0] != '\0') {
        if (cleft_path_join(path, sizeof(path), home, ".gitconfig") == CLEFT_OK) {
            parse_config_file(path, cfg);
        }
    }
    if (cleft_path_join(path, sizeof(path), common_dir, "config") == CLEFT_OK) {
        parse_config_file(path, cfg);
    }
    if (cfg->worktree_config) {
        if (cleft_path_join(path, sizeof(path), git_dir, "config.worktree") == CLEFT_OK) {
            parse_config_file(path, cfg);
        }
    }
    if (cfg->has_include_if && worktree_dir != NULL) {
        (void)load_config_via_git(worktree_dir, cfg);
    }
    return CLEFT_OK;
}
