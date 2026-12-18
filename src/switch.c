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
#include <strings.h>
#include <sys/mman.h>
#include <sys/wait.h>

typedef struct {
    const cleft_repo *repo;
    const char *ref;
    char cwd[CLEFT_PATH_MAX];
    char index[CLEFT_PATH_MAX];
    char lock[CLEFT_PATH_MAX];
    char head_lock[CLEFT_PATH_MAX];
    int index_fd;
    pid_t ident_pid;
    int ident_fd;
    cleft_oid head, target;
    bool common_bare, ignore_case, published;
} switch_state;

static int compare_paths(const void *a, const void *b) {
    return strcasecmp(*(const char *const *)a, *(const char *const *)b);
}

static bool distinct_targets(const cleft_diff *diff) {
    if (diff->count < 2) return true;
    const char **paths = calloc(diff->count, sizeof(*paths));
    if (!paths) return false;
    size_t n = 0;
    for (size_t i = 0; i < diff->count; i++)
        if (diff->items[i].kind != CLEFT_DELETE) paths[n++] = diff->items[i].after.path;
    qsort(paths, n, sizeof(*paths), compare_paths);
    bool ok = true;
    for (size_t i = 0; ok && i < n; i++) {
        if (i && !strcasecmp(paths[i - 1], paths[i])) ok = false;
        char buf[CLEFT_PATH_MAX];
        strcpy(buf, paths[i]);
        const char *prefix = buf;
        char *slash;
        while ((slash = strrchr(buf, '/'))) {
            *slash = 0;
            if (bsearch(&prefix, paths, n, sizeof(*paths), compare_paths)) ok = false;
        }
    }
    free(paths);
    return ok;
}

typedef struct {
    char *temp;
    struct stat original;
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
    size_t n = e->path_len;
    return (e->mode == 0100644 || e->mode == 0100755 || e->mode == 0120000) &&
           !(e->ext_flags & CLEFT_CE_EXT_SKIP_WORKTREE) &&
           !(n >= 14 && (n == 14 || e->path[n - 15] == '/') && cleft_str_eq_ci(e->path + n - 14, ".gitattributes")) &&
           !(n >= 11 && (n == 11 || e->path[n - 12] == '/') && cleft_str_eq_ci(e->path + n - 11, ".gitmodules"));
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
        if (idx) {
            size_t pos = cleft_index_lower_bound(idx, buf, (size_t)(p - buf));
            if (pos < idx->count && !strcmp(buf, idx->entries[pos].path)) return false;
        }
        if (lstat(buf, &st)) {
            if (errno != ENOENT) return false;
            if (create && mkdir(buf, 0777) &&
                (errno != EEXIST || lstat(buf, &st) || !S_ISDIR(st.st_mode))) return false;
        } else if (!S_ISDIR(st.st_mode) || (idx && cleft_joined_stat(buf, ".gitattributes", NULL, false))) return false;
        *p = '/';
    }
    return true;
}

static bool prepare(const cleft_index *idx, cleft_hash_alg alg, const cleft_diff *diff, size_t j, replacement *file) {
    cleft_change *c = &diff->items[j];
    const char *path = c->after.path;
    if ((j && strcmp(diff->items[j - 1].after.path, path) >= 0) || !parents_safe(path, idx, false)) return false;
    if (c->kind != CLEFT_DELETE && !supported(&c->after)) return false;
    size_t i = cleft_index_lower_bound(idx, path, c->after.path_len);
    c->index_pos = i;
    const cleft_index_entry *e = i < idx->count ? &idx->entries[i] : NULL;
    if (c->kind == CLEFT_ADD) {
        struct stat st;
        if ((e && !strcmp(e->path, path)) || !lstat(path, &st) || errno != ENOENT) return false;
        char prefix[CLEFT_PATH_MAX];
        size_t len = c->after.path_len;
        memcpy(prefix, path, len);
        prefix[len++] = '/';
        size_t lo = cleft_index_lower_bound(idx, prefix, len);
        if (lo < idx->count && !strncmp(idx->entries[lo].path, prefix, len)) return false;
    } else if (!e || strcmp(e->path, path) || e->mode != c->before.mode ||
               !cleft_oid_eq(&e->oid, &c->before.oid) || (e->flags & CLEFT_CE_VALID) ||
               e->ext_flags || !matches(path, e, alg, &file->original)) return false;
    return true;
}

static bool stage_file(cleft_odb *odb, cleft_change *c, replacement *file, size_t slot) {
    cleft_index_entry *entry = &c->after;
    char parent[CLEFT_PATH_MAX], name[80];
    if (!parents_safe(entry->path, NULL, true) || cleft_path_dirname(entry->path, parent, sizeof(parent))) return false;
    snprintf(name, sizeof(name), ".cleft-%ld-%zu", (long)getpid(), slot);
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
    if (!target.has_stat || !matches(temp, entry, odb->hash_alg, &st)) return false;
    cleft_index_entry_set_stat(entry, &target.out_stat);
    return true;
}

typedef struct {
    cleft_odb *odb;
    const cleft_diff *diff;
    replacement *files;
    const cleft_index *index;
    _Atomic size_t next;
} stage_work;

static void *stage_batch(void *arg) {
    stage_work *work = arg;
    for (;;) {
        size_t i = work->next++;
        if (i >= work->diff->count) return NULL;
        cleft_change *c = &work->diff->items[i];
        if (work->index) {
            if (!prepare(work->index, work->odb->hash_alg, work->diff, i, &work->files[i])) return work;
        } else if (c->kind != CLEFT_DELETE && !stage_file(work->odb, c, &work->files[i], i)) return work;
    }
}

static bool stage_files(cleft_odb *odb, const cleft_diff *diff, replacement *files, const cleft_index *index) {
    stage_work work = {.odb = odb, .diff = diff, .files = files, .index = index};
    pthread_t workers[3];
    size_t n = 0;
    while (n < 3 && diff->count >= 32 * (n + 1) &&
           !pthread_create(&workers[n], NULL, stage_batch, &work)) n++;
    bool ok = !stage_batch(&work);
    while (n) {
        void *failed;
        if (pthread_join(workers[--n], &failed) || failed) ok = false;
    }
    return ok;
}

static void prune(const char *path, const char *cwd) {
    char buf[CLEFT_PATH_MAX];
    strcpy(buf, path);
    char *slash;
    while ((slash = strrchr(buf, '/'))) {
        *slash = 0;
        char dir[CLEFT_PATH_MAX];
        if (cleft_path_realpath(buf, dir, sizeof(dir)) || cleft_path_is_within(dir, cwd) || rmdir(buf)) break;
    }
}

static int install(const cleft_change *c, replacement *file, const char *cwd) {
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
    prune(path, cwd);
    return 0;
}

static int rebuild_index(const switch_state *state, const cleft_index *idx,
                         const cleft_diff *diff, cleft_hash_alg alg) {
    cleft_index_entry *entries = calloc(idx->count + diff->count, sizeof(*entries));
    if (!entries) return CLEFT_ERR_NOMEM;
    size_t i = 0, count = 0;
    for (size_t j = 0; j <= diff->count; j++) {
        const cleft_change *c = j < diff->count ? &diff->items[j] : NULL;
        size_t end = c ? c->index_pos : idx->count;
        while (i < end) {
            cleft_index_entry *e = &entries[count++];
            *e = idx->entries[i++];
            if (e->mtime_sec >= idx->index_mtime.tv_sec) e->file_size = 0;
        }
        if (!c) break;
        if (c->kind != CLEFT_ADD) i++;
        if (c->kind != CLEFT_DELETE) entries[count++] = c->after;
    }
    int rc = cleft_index_write(state->lock, (int)idx->version, alg, entries, count, false);
    free(entries);
    return rc;
}

static int update_index(const switch_state *state, const cleft_index *idx,
                        const cleft_diff *diff, cleft_hash_alg alg) {
    for (size_t j = 0; j < diff->count; j++) {
        cleft_change_kind kind = diff->items[j].kind;
        if (kind == CLEFT_ADD || kind == CLEFT_DELETE) return rebuild_index(state, idx, diff, alg);
    }
    size_t rawsz = cleft_oid_rawsz(alg);
    uint8_t *data = idx->mmap_base;
    if (mprotect(data, idx->mmap_len, PROT_READ | PROT_WRITE)) return CLEFT_ERR_IO;
    for (size_t i = 0; i < idx->count; i++) {
        const cleft_index_entry *e = &idx->entries[i];
        if (e->file_size && e->mtime_sec >= idx->index_mtime.tv_sec)
            cleft_put_be32(data + e->offset + offsetof(cleft_index_entry, file_size), 0);
    }
    for (size_t j = 0; j < diff->count; j++) {
        const cleft_change *c = &diff->items[j];
        uint8_t *dest = data + idx->entries[c->index_pos].offset;
        for (size_t k = 0; k < 40; k += 4) {
            uint32_t word;
            memcpy(&word, (const uint8_t *)&c->after + k, sizeof(word));
            cleft_put_be32(dest + k, word);
        }
        memcpy(dest + 40, c->after.oid.bytes, rawsz);
    }
    cleft_oid checksum;
    int rc = cleft_hash_buffer(alg, data, idx->entries_end, &checksum);
    if (!rc) {
        memcpy(data + idx->entries_end, checksum.bytes, rawsz);
        rc = cleft_write_all(state->index_fd, data, idx->entries_end + rawsz);
    }
    return rc;
}

static bool start_ident(switch_state *state) {
    int fds[2];
    if (pipe(fds)) return false;
    pid_t pid = fork();
    if (!pid) {
        close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) < 0) _exit(127);
        if (fds[1] != STDOUT_FILENO) close(fds[1]);
        execlp("git", "git", "var", "GIT_COMMITTER_IDENT", (char *)NULL);
        _exit(127);
    }
    close(fds[1]);
    if (pid < 0) {
        close(fds[0]);
        return false;
    }
    state->ident_pid = pid;
    state->ident_fd = fds[0];
    return true;
}

static char *finish_ident(switch_state *state) {
    FILE *stream = fdopen(state->ident_fd, "r");
    char *ident = NULL;
    size_t cap = 0;
    ssize_t n = stream ? getline(&ident, &cap, stream) : -1;
    if (stream) fclose(stream);
    else close(state->ident_fd);
    int status;
    pid_t pid;
    do {
        pid = waitpid(state->ident_pid, &status, 0);
    } while (pid < 0 && errno == EINTR);
    state->ident_pid = 0;
    if (pid < 0 || !WIFEXITED(status) || WEXITSTATUS(status) || n < 2 || ident[n - 1] != '\n') {
        free(ident);
        return NULL;
    }
    ident[n - 1] = 0;
    return ident;
}

typedef struct {
    const cleft_index *index;
    cleft_hash_alg alg;
    bool valid;
} index_check;

static void *verify_index(void *arg) {
    index_check *check = arg;
    const cleft_index *idx = check->index;
    size_t body = idx->mmap_len - cleft_oid_rawsz(check->alg);
    cleft_oid checksum;
    check->valid = !cleft_hash_buffer(check->alg, idx->mmap_base, body, &checksum) &&
                   !memcmp(checksum.bytes, idx->mmap_base + body, checksum.len);
    return NULL;
}

static replacement *preflight(cleft_odb *odb, const cleft_oid *from, const cleft_oid *to,
                              const cleft_index *idx, cleft_diff *diff) {
    if (idx->has_split_or_sparse || idx->has_unmerged) return NULL;
    index_check check = {.index = idx, .alg = odb->hash_alg};
    pthread_t verifier;
    bool parallel = idx->mmap_len >= 262144 && !pthread_create(&verifier, NULL, verify_index, &check);
    if (!parallel) verify_index(&check);
    replacement *files = NULL;
    if (cleft_tree_diff(odb, from, to, idx, diff)) goto done;
    for (size_t i = 0; i < idx->count; i++) {
        const cleft_index_entry *e = &idx->entries[i];
        if (!supported(e) || (i && strcmp(idx->entries[i - 1].path, e->path) >= 0)) goto done;
    }
    files = calloc(diff->count + 1, sizeof(*files));
    if (files && !stage_files(odb, diff, files, idx)) {
        free(files);
        files = NULL;
    }
done:
    if (parallel) pthread_join(verifier, NULL);
    if (!check.valid) {
        free(files);
        return NULL;
    }
    return files;
}

static int checkout(cleft_odb *odb, const cleft_index *idx, const cleft_diff *diff,
                    switch_state *state, const char *message, replacement *files) {
    int rc = CLEFT_ERR_FALLBACK;
    const cleft_repo *repo = state->repo;
    char head[CLEFT_PATH_MAX], log[CLEFT_PATH_MAX];
    char target_lock[CLEFT_PATH_MAX];
    int log_fd = -1;
    bool locked_target = false;
    char *ident = NULL;
    cleft_buf line = {0};
    if ((state->ignore_case && !distinct_targets(diff)) ||
        cleft_path_join(head, sizeof(head), repo->git_dir, "HEAD") ||
        cleft_path_join(log, sizeof(log), repo->git_dir, "logs/HEAD") ||
        snprintf(target_lock, sizeof(target_lock), "%s/%s.lock", repo->common_dir, state->ref) >= CLEFT_PATH_MAX)
        goto done;
    log_fd = open(log, O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (log_fd < 0 && errno != ENOENT) goto done;
    if (log_fd >= 0) {
        char old[65], target[65];
        struct stat st;
        cleft_oid_to_hex(&state->head, old);
        cleft_oid_to_hex(&state->target, target);
        if (!state->ident_pid || fstat(log_fd, &st) || !S_ISREG(st.st_mode) ||
            !(ident = finish_ident(state)) ||
            cleft_buf_appendf(&line, "%s %s %s\t%s\n", old, target, ident, message)) goto done;
    }
    int fd = open(target_lock, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0666);
    if (fd < 0) goto done;
    locked_target = true;
    close(fd);
    cleft_oid current;
    if (cleft_refs_is_symref(repo->common_dir, state->ref) ||
        cleft_refs_resolve_ref(repo->git_dir, repo->common_dir, odb->hash_alg, state->ref, &current) ||
        !cleft_oid_eq(&current, &state->target)) goto done;
    if (!stage_files(odb, diff, files, NULL)) goto done;
    if (update_index(state, idx, diff, odb->hash_alg)) goto done;
    int closed = close(state->index_fd);
    state->index_fd = -1;
    if (closed) goto done;
    rc = 1;
    for (size_t i = 0; i < diff->count; i++) {
        if (install(&diff->items[i], &files[i], state->cwd)) {
            fprintf(stderr, "cannot install %s\n", diff->items[i].after.path);
            goto done;
        }
        free(files[i].temp);
        files[i].temp = NULL;
    }
    if (rename(state->lock, state->index)) {
        perror(state->index);
        goto done;
    }
    state->published = true;
    bool logged = log_fd < 0 || !cleft_write_all(log_fd, line.data, line.len);
    if (!logged) perror(log);
    if (rename(state->head_lock, head)) {
        perror(head);
        goto done;
    }
    state->head_lock[0] = '\0';
    rc = logged ? 0 : 1;
done:
    if (locked_target) unlink(target_lock);
    if (log_fd >= 0) close(log_fd);
    cleft_buf_free(&line);
    free(ident);
    for (size_t i = 0; i < diff->count; i++) {
        if (files[i].temp) {
            unlink(files[i].temp);
            free(files[i].temp);
        }
    }
    free(files);
    return rc;
}

static bool eligible(const cleft_repo *repo, cleft_config *cfg, switch_state *state) {
    char hook[CLEFT_PATH_MAX], attrs[CLEFT_PATH_MAX];
    cleft_config_extra extra;
    if (cleft_config_load_ex(repo->git_dir, repo->common_dir, repo->top_level, NULL, cfg, &extra) ||
        extra.has_worktree || cfg->sparse_checkout || cfg->has_content_filter || cfg->has_config_hooks || cfg->hooks_path[0] ||
        cfg->has_reftable || cfg->has_promisor || cfg->has_fsmonitor || cfg->autocrlf || cfg->attributes_file[0] ||
        !cfg->symlinks || extra.has_invalid_config || extra.has_onbranch_include || extra.has_attr_tree ||
        cleft_path_join(hook, sizeof(hook), repo->common_dir, "hooks/post-checkout") || !access(hook, X_OK) ||
        (cleft_xdg_git_path("attributes", attrs, sizeof(attrs)) && !access(attrs, F_OK)) ||
        !access("/etc/gitattributes", F_OK) ||
        cleft_joined_stat(repo->common_dir, "info/attributes", NULL, false) ||
        cleft_joined_stat(repo->top_level, ".gitattributes", NULL, false)) return false;
    const char *states[] = {"MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD", "rebase-apply",
                            "rebase-merge", "sequencer", "BISECT_LOG"};
    for (size_t i = 0; i < sizeof(states) / sizeof(*states); i++)
        if (cleft_joined_stat(repo->git_dir, states[i], NULL, false)) return false;
    state->common_bare = extra.common_bare;
    state->ignore_case = cfg->ignore_case;
#ifdef __APPLE__
    state->ignore_case = true;
#endif
    return true;
}

static int switch_locked(switch_state *state, cleft_odb *odb, const char *branch) {
    const cleft_repo *repo = state->repo;
    const char *ref = state->ref;
    cleft_oid from, to;
    char sym[CLEFT_PATH_MAX], hex[65], message[2 * CLEFT_PATH_MAX + 64];
    cleft_hash_alg alg = odb->hash_alg;
    if (cleft_refs_read_head(repo->git_dir, repo->common_dir, alg, &state->head, sym, sizeof(sym)) ||
        !strcmp(sym, ref) || cleft_refs_is_symref(repo->common_dir, ref) ||
        cleft_refs_resolve_ref(repo->git_dir, repo->common_dir, alg, ref, &state->target) ||
        cleft_refs_commit_tree(odb, &state->head, &from, NULL, NULL) ||
        cleft_refs_commit_tree(odb, &state->target, &to, NULL, NULL)) return CLEFT_ERR_FALLBACK;
    int rc = cleft_refs_check_worktrees(repo->common_dir, ref, !state->common_bare, NULL, NULL, NULL);
    if (rc == CLEFT_ERR_EXISTS) {
        fprintf(stderr, "fatal: '%s' is already checked out in another worktree\n", branch);
        return 128;
    }
    if (rc) return CLEFT_ERR_FALLBACK;
    cleft_oid_to_hex(&state->head, hex);
    snprintf(message, sizeof(message), "checkout: moving from %s to %s",
             !strncmp(sym, "refs/heads/", 11) ? sym + 11 : hex, branch);
    cleft_index idx;
    if (cleft_joined_stat(repo->git_dir, "logs/HEAD", NULL, false) && !start_ident(state))
        return CLEFT_ERR_FALLBACK;
    if (cleft_index_read(state->index, alg, &idx)) return CLEFT_ERR_FALLBACK;
    cleft_diff diff = {0};
    rc = CLEFT_ERR_FALLBACK;
    replacement *files = preflight(odb, &from, &to, &idx, &diff);
    if (files) rc = checkout(odb, &idx, &diff, state, message, files);
    cleft_diff_free(&diff);
    cleft_index_free(&idx);
    return rc;
}

static int native_switch(const char *branch) {
    cleft_repo repo;
    cleft_config cfg;
    char ref[CLEFT_PATH_MAX];
    switch_state state = {.repo = &repo, .ref = ref};
    if (getenv("GIT_DIR") || getenv("GIT_WORK_TREE") || getenv("GIT_COMMON_DIR") || getenv("GIT_INDEX_FILE") ||
        getenv("GIT_OBJECT_DIRECTORY") || getenv("GIT_ATTR_SOURCE") || !cleft_refs_is_valid_branch_name(branch) ||
        cleft_path_join(ref, sizeof(ref), "refs/heads", branch) ||
        cleft_repo_discover(NULL, &repo) || repo.is_bare || !eligible(&repo, &cfg, &state) ||
        !getcwd(state.cwd, sizeof(state.cwd)) ||
        cleft_path_join(state.head_lock, sizeof(state.head_lock), repo.git_dir, "HEAD.lock") ||
        cleft_path_join(state.index, sizeof(state.index), repo.git_dir, "index") ||
        cleft_path_join(state.lock, sizeof(state.lock), repo.git_dir, "index.lock") || chdir(repo.top_level))
        return CLEFT_ERR_FALLBACK;
    int fd = open(state.lock, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0666);
    if (fd < 0) return CLEFT_ERR_FALLBACK;
    state.index_fd = fd;
    fd = open(state.head_lock, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0666);
    if (fd < 0) {
        perror(state.head_lock);
        close(state.index_fd);
        unlink(state.lock);
        return 1;
    }
    bool ready = dprintf(fd, "ref: %s\n", ref) > 0 && !fsync(fd);
    if (close(fd) || !ready) {
        perror(state.head_lock);
        unlink(state.head_lock);
        close(state.index_fd);
        unlink(state.lock);
        return 1;
    }
    cleft_odb odb;
    int rc = CLEFT_ERR_FALLBACK;
    if (!cleft_odb_open(&odb, repo.common_dir, cfg.hash_alg)) {
        rc = switch_locked(&state, &odb, branch);
        cleft_odb_close(&odb);
    }
    if (state.ident_pid) free(finish_ident(&state));
    if (state.head_lock[0]) unlink(state.head_lock);
    if (state.index_fd >= 0) close(state.index_fd);
    if (!state.published) unlink(state.lock);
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
            if (rc == CLEFT_ERR_FALLBACK && fchdir(cwd)) rc = 1;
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
