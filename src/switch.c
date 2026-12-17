#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "switch.h"
#include "config.h"
#include "cow.h"
#include "hash.h"
#include "refs.h"
#include "worktree.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    char *temp;
    struct stat original;
    size_t slot;
} replacement;

static bool matches(const char *path, const cleft_index_entry *entry, cleft_hash_alg alg, struct stat *st) {
    cleft_oid oid;
    if (lstat(path, st)) return false;
    if (S_ISLNK(entry->mode)) {
        char target[CLEFT_PATH_MAX];
        ssize_t n = readlink(path, target, sizeof(target));
        return n > 0 && (size_t)n < sizeof(target) &&
               !cleft_hash_git_object(alg, "blob", target, (size_t)n, true, &oid) && cleft_oid_eq(&oid, &entry->oid);
    }
    if (!S_ISREG(st->st_mode) || ((st->st_mode ^ entry->mode) & 0100)) return false;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    int rc = cleft_hash_file_as_blob(alg, fd, (uint64_t)st->st_size, true, &oid);
    close(fd);
    return !rc && cleft_oid_eq(&oid, &entry->oid);
}

static bool supported(const cleft_index_entry *e) {
    const char *base = strrchr(e->path, '/');
    base = base ? base + 1 : e->path;
    return (e->mode == 0100644 || e->mode == 0100755 || e->mode == 0120000) &&
           !cleft_str_eq_ci(base, ".gitattributes") && !cleft_str_eq_ci(base, ".gitmodules") &&
           !(e->ext_flags & CLEFT_CE_EXT_SKIP_WORKTREE);
}

static int compare_path(const void *key, const void *value) {
    const cleft_index_entry *entry = value;
    return strcmp(key, entry->path);
}

static bool parents_safe(const char *path, const cleft_index *idx, bool create) {
    char buf[CLEFT_PATH_MAX];
    if (!cleft_path_is_safe(path, strlen(path))) return false;
    strcpy(buf, path);
    for (char *p = buf; *p; p++) {
#ifdef __APPLE__
        if ((unsigned char)*p >= 128) return false;
#endif
        if (*p != '/') continue;
        *p = 0;
        struct stat st;
        if (idx && idx->count && bsearch(buf, idx->entries, idx->count, sizeof(*idx->entries), compare_path)) return false;
        if (lstat(buf, &st)) {
            if (errno != ENOENT || (create && mkdir(buf, 0777))) return false;
        } else if (!S_ISDIR(st.st_mode) || (idx && cleft_joined_stat(buf, ".gitattributes", NULL, false))) return false;
        *p = '/';
    }
    return true;
}

static bool prepare(const cleft_index *idx, cleft_hash_alg alg, const cleft_diff *diff,
                    replacement *files, cleft_index_entry *next, size_t *count) {
    size_t i = 0;
    for (size_t j = 0; j < idx->count; j++) {
        if (!supported(&idx->entries[j])) return false;
    }
    for (size_t j = 0; j < diff->count; j++) {
        const cleft_change *c = &diff->items[j];
        const char *path = c->after.path;
        if (!parents_safe(path, idx, false)) return false;
        while (i < idx->count && strcmp(idx->entries[i].path, path) < 0)
            next[(*count)++] = idx->entries[i++];
        const cleft_index_entry *e = i < idx->count ? &idx->entries[i] : NULL;
        if (c->kind == CLEFT_ADD) {
            struct stat st;
            if ((e && !strcmp(e->path, path)) || !lstat(path, &st) || errno != ENOENT) return false;
        } else {
            if (!e || strcmp(e->path, path) || e->mode != c->before.mode || !cleft_oid_eq(&e->oid, &c->before.oid) ||
                (e->flags & CLEFT_CE_VALID) || e->ext_flags || !matches(path, e, alg, &files[j].original)) return false;
            i++;
        }
        if (c->kind != CLEFT_DELETE) {
            if (!supported(&c->after)) return false;
            files[j].slot = *count;
            next[(*count)++] = c->after;
        }
    }
    while (i < idx->count) next[(*count)++] = idx->entries[i++];
    for (i = 1; i < *count; i++)
        if (strcmp(next[i - 1].path, next[i].path) >= 0) return false;
    for (i = 0; i < diff->count; i++) {
        const cleft_change *c = &diff->items[i];
        if (c->kind != CLEFT_ADD) continue;
        char prefix[CLEFT_PATH_MAX];
        memcpy(prefix, c->after.path, c->after.path_len);
        prefix[c->after.path_len] = '/';
        size_t len = c->after.path_len + 1;
        size_t lo = files[i].slot + 1, hi = *count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (strncmp(next[mid].path, prefix, len) < 0) lo = mid + 1;
            else hi = mid;
        }
        if (lo < *count && !strncmp(next[lo].path, prefix, len)) return false;
    }
    return true;
}

static bool stage_file(cleft_odb *odb, const cleft_change *c, replacement *file, cleft_index_entry *entry) {
    char parent[CLEFT_PATH_MAX], name[80];
    if (!parents_safe(entry->path, NULL, true) || cleft_path_dirname(entry->path, parent, sizeof(parent))) return false;
    snprintf(name, sizeof(name), ".cleft-%ld-%zu", (long)getpid(), file->slot);
    char *temp = cleft_path_join_alloc(parent, name);
    if (!temp) return false;
    struct stat st;
    if (c->donor && parents_safe(c->donor->path, NULL, false) &&
        !lstat(c->donor->path, &st) && S_ISREG(st.st_mode) && (st.st_mode & 07777) == (entry->mode & 0777) &&
        !cleft_cow_clone_file_simple(c->donor->path, temp, (mode_t)(entry->mode & 0777))) {
        if (matches(temp, entry, odb->hash_alg, &st)) {
            file->temp = temp;
            cleft_index_entry_set_stat(entry, &st);
            return true;
        }
        unlink(temp);
    }
    cleft_target_entry target = {.mode = entry->mode, .oid = entry->oid};
    if (write_odb_entry_at(odb, AT_FDCWD, temp, &target, S_ISLNK(entry->mode))) {
        free(temp);
        return false;
    }
    file->temp = temp;
    if (!target.has_stat || (S_ISLNK(entry->mode) && !matches(temp, entry, odb->hash_alg, &st))) return false;
    cleft_index_entry_set_stat(entry, &target.out_stat);
    return true;
}

static void prune(const char *path) {
    char buf[CLEFT_PATH_MAX];
    strcpy(buf, path);
    char *slash;
    while ((slash = strrchr(buf, '/'))) {
        *slash = 0;
        if (rmdir(buf)) break;
    }
}

static int install(const cleft_change *c, replacement *file) {
    const char *path = c->after.path;
    if (!parents_safe(path, NULL, false)) return -1;
    if (c->kind == CLEFT_ADD) {
#ifdef __APPLE__
        return renamex_np(file->temp, path, RENAME_EXCL);
#else
        return renameat2(AT_FDCWD, file->temp, AT_FDCWD, path, RENAME_NOREPLACE);
#endif
    }
    struct stat st;
    if (lstat(path, &st) || st.st_dev != file->original.st_dev || st.st_ino != file->original.st_ino ||
        st.st_size != file->original.st_size || st.st_mode != file->original.st_mode ||
#ifdef __APPLE__
        st.st_ctimespec.tv_nsec != file->original.st_ctimespec.tv_nsec ||
#else
        st.st_ctim.tv_nsec != file->original.st_ctim.tv_nsec ||
#endif
        st.st_ctime != file->original.st_ctime) return -1;
    if (file->temp) return rename(file->temp, path);
    if (unlink(path)) return -1;
    prune(path);
    return 0;
}

static int checkout(cleft_odb *odb, const cleft_index *idx, const cleft_diff *diff,
                    const char *index, const char *lock, const char *ref, const char *message, bool *published) {
    int rc = CLEFT_ERR_FALLBACK;
    size_t count = 0;
    replacement *files = calloc(diff->count + 1, sizeof(*files));
    cleft_index_entry *next = calloc(idx->count + diff->count + 1, sizeof(*next));
    if (!files || !next || !prepare(idx, odb->hash_alg, diff, files, next, &count)) goto done;
    for (size_t i = 0; i < diff->count; i++) {
        cleft_change *c = &diff->items[i];
        if (c->kind != CLEFT_DELETE && !stage_file(odb, c, &files[i], &next[files[i].slot])) goto done;
    }
    if (cleft_index_write(lock, (int)idx->version, odb->hash_alg, next, count, false)) goto done;
    rc = 1;
    for (size_t i = 0; i < diff->count; i++) {
        if (install(&diff->items[i], &files[i])) {
            fprintf(stderr, "cannot install %s\n", diff->items[i].after.path);
            goto done;
        }
        free(files[i].temp);
        files[i].temp = NULL;
    }
    if (rename(lock, index)) {
        perror(index);
        goto done;
    }
    *published = true;
    rc = cleft_run_git(NULL, (const char *[]){"symbolic-ref", "-m", message, "HEAD", ref, NULL}, NULL, NULL, NULL, 0);
done:
    for (size_t i = 0; files && i < diff->count; i++) {
        if (files[i].temp) {
            unlink(files[i].temp);
            free(files[i].temp);
        }
    }
    free(files);
    free(next);
    return rc;
}

static bool eligible(const cleft_repo *repo, cleft_config *cfg) {
    char hook[CLEFT_PATH_MAX], attrs[CLEFT_PATH_MAX];
    cleft_config_extra extra;
    if (cleft_config_load_ex(repo->git_dir, repo->common_dir, repo->top_level, NULL, cfg, &extra) ||
        cfg->sparse_checkout || cfg->has_content_filter || cfg->has_config_hooks || cfg->hooks_path[0] ||
        cfg->has_reftable || cfg->has_promisor || cfg->has_fsmonitor || cfg->autocrlf || cfg->attributes_file[0] ||
        !cfg->symlinks || extra.has_invalid_config || extra.has_onbranch_include || extra.has_attr_tree ||
        cleft_path_join(hook, sizeof(hook), repo->common_dir, "hooks/post-checkout") || !access(hook, X_OK) ||
        (cleft_xdg_git_path("attributes", attrs, sizeof(attrs)) && !access(attrs, F_OK)) ||
        !access("/etc/gitattributes", F_OK) ||
        cleft_joined_stat(repo->common_dir, "info/attributes", NULL, false) ||
        cleft_joined_stat(repo->top_level, ".gitattributes", NULL, false)) return false;
    const char *states[] = {"HEAD.lock", "MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD", "rebase-apply",
                            "rebase-merge", "sequencer", "BISECT_LOG"};
    for (size_t i = 0; i < sizeof(states) / sizeof(*states); i++)
        if (cleft_joined_stat(repo->git_dir, states[i], NULL, false)) return false;
    return true;
}

static int switch_locked(const cleft_repo *repo, cleft_odb *odb, const char *branch, const char *ref,
                         const char *index, const char *lock, bool *published) {
    cleft_oid head, target, from, to;
    char sym[CLEFT_PATH_MAX], hex[65], message[2 * CLEFT_PATH_MAX + 64];
    cleft_hash_alg alg = odb->hash_alg;
    if (cleft_refs_read_head(repo->git_dir, repo->common_dir, alg, &head, sym, sizeof(sym)) ||
        !strcmp(sym, ref) || cleft_refs_is_symref(repo->common_dir, ref) ||
        cleft_refs_resolve_ref(repo->git_dir, repo->common_dir, alg, ref, &target) ||
        cleft_refs_commit_tree(odb, &head, &from, NULL, NULL) ||
        cleft_refs_commit_tree(odb, &target, &to, NULL, NULL)) return CLEFT_ERR_FALLBACK;
    int rc = cleft_refs_check_worktrees(repo->common_dir, ref, true, NULL, NULL, NULL);
    if (rc == CLEFT_ERR_EXISTS) {
        fprintf(stderr, "fatal: '%s' is already checked out in another worktree\n", branch);
        return 128;
    }
    if (rc) return CLEFT_ERR_FALLBACK;
    cleft_oid_to_hex(&head, hex);
    snprintf(message, sizeof(message), "checkout: moving from %s to %s",
             !strncmp(sym, "refs/heads/", 11) ? sym + 11 : hex, branch);
    cleft_index idx;
    if (cleft_index_read(index, alg, &idx)) return CLEFT_ERR_FALLBACK;
    cleft_diff diff = {0};
    rc = CLEFT_ERR_FALLBACK;
    size_t body = idx.mmap_len - cleft_oid_rawsz(alg);
    cleft_oid checksum;
    if (!idx.has_split_or_sparse && !idx.has_unmerged &&
        !cleft_hash_buffer(alg, idx.mmap_base, body, &checksum) &&
        !memcmp(checksum.bytes, idx.mmap_base + body, checksum.len) &&
        !cleft_tree_diff(odb, &from, &to, &idx, &diff))
        rc = checkout(odb, &idx, &diff, index, lock, ref, message, published);
    cleft_diff_free(&diff);
    cleft_index_free(&idx);
    return rc;
}

static int native_switch(const char *branch) {
    cleft_repo repo;
    cleft_config cfg;
    char ref[CLEFT_PATH_MAX], index[CLEFT_PATH_MAX], lock[CLEFT_PATH_MAX];
    if (getenv("GIT_DIR") || getenv("GIT_WORK_TREE") || getenv("GIT_COMMON_DIR") || getenv("GIT_INDEX_FILE") ||
        getenv("GIT_OBJECT_DIRECTORY") ||
        getenv("GIT_ATTR_SOURCE") || !cleft_refs_is_valid_branch_name(branch) ||
        cleft_path_join(ref, sizeof(ref), "refs/heads", branch) ||
        cleft_repo_discover(NULL, &repo) || repo.is_bare || !eligible(&repo, &cfg) ||
        cleft_path_join(index, sizeof(index), repo.git_dir, "index") ||
        cleft_path_join(lock, sizeof(lock), repo.git_dir, "index.lock") || chdir(repo.top_level))
        return CLEFT_ERR_FALLBACK;
    int fd = open(lock, O_CREAT | O_EXCL | O_WRONLY, 0666);
    if (fd < 0) return CLEFT_ERR_FALLBACK;
    close(fd);
    bool published = false;
    cleft_odb odb;
    int rc = CLEFT_ERR_FALLBACK;
    if (!cleft_odb_open(&odb, repo.common_dir, cfg.hash_alg)) {
        rc = switch_locked(&repo, &odb, branch, ref, index, lock, &published);
        cleft_odb_close(&odb);
    }
    if (!published) unlink(lock);
    return rc;
}

int cleft_cmd_switch(int argc, char **argv) {
    bool quiet = false, json = false, delegate = false;
    const char *branch = NULL;
    int out = 1;
    for (int i = 1; i < argc; i++) {
        char *arg = argv[i];
        if (!strcmp(arg, "--json")) {
            json = true;
            continue;
        }
        argv[out++] = arg;
        if (!strcmp(arg, "-q") || !strcmp(arg, "--quiet")) quiet = true;
        else if (*arg == '-' || branch) delegate = true;
        else branch = arg;
    }
    argv[out] = NULL;
    if (!delegate && branch) {
        int cwd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (cwd >= 0) {
            int rc = native_switch(branch);
            if (rc == CLEFT_ERR_FALLBACK && fchdir(cwd)) return 1;
            close(cwd);
            if (rc != CLEFT_ERR_FALLBACK) {
                if (!rc && json) {
                    cleft_buf buf = {0};
                    cleft_json_append_escaped(&buf, branch);
                    printf("{\"branch\":%s}\n", buf.data);
                    cleft_buf_free(&buf);
                } else if (!rc && !quiet) fprintf(stderr, "Switched to branch '%s'\n", branch);
                return rc < 0 ? 1 : rc;
            }
        }
    }
    argv[-1] = "git";
    execvp("git", argv - 1);
    return 127;
}
