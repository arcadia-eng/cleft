#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "status.h"
#include "config.h"
#include "hash.h"
#include "index.h"
#include "util.h"
#include "worktree.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static source_repo repo;
static source_config cfg;
static source_index idx;
static char root[SOURCE_PATH_MAX];

typedef struct Path Path;
struct Path {
    Path *next, *modified, **link, *recheck;
    const source_index_entry *entry;
    size_t slot;
    char x, y;
    bool directory, linked;
    char name[];
};

static Path **table, **dirty, *modified;
static Path *links;
static char untracked;
static bool ordered, default_order;
static size_t buckets, count, capacity;
static source_arena arena;

static Path *lookup(const char *name) {
    size_t h = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        h = h * 131 + *p;
    Path **head = &table[h % buckets];
    for (Path *p = *head; p; p = p->next)
        if (!strcmp(p->name, name))
            return p;
    Path *p = source_arena_alloc(&arena, sizeof(*p) + strlen(name) + 1, _Alignof(Path));
    if (!p)
        return NULL;
    *p = (Path){.next = *head, .x = ' ', .y = ' '};
    strcpy(p->name, name);
    *head = p;
    return p;
}

static bool mark(Path *p, char x, char y) {
    if (!p)
        return false;
    if (p->x == x && p->y == y)
        return true;
    if (p->link) {
        *p->link = p->modified;
        if (p->modified)
            p->modified->link = p->link;
        p->link = NULL;
    }
    if (x != '?' && y != ' ') {
        p->modified = modified;
        if (modified)
            modified->link = &p->modified;
        modified = p;
        p->link = &modified;
    }
    ordered = false;
    if (x == ' ' && y == ' ') {
        if (p->slot) {
            dirty[p->slot - 1] = dirty[--count];
            dirty[p->slot - 1]->slot = p->slot;
            p->slot = 0;
        }
    } else if (!p->slot) {
        if (count == capacity) {
            size_t n = capacity * 2 + 32;
            Path **next = realloc(dirty, n * sizeof(*dirty));
            if (!next)
                return false;
            dirty = next;
            capacity = n;
        }
        dirty[count++] = p;
        p->slot = count;
    }
    p->x = x;
    p->y = y;
    return true;
}

static void clear_snapshot(void) {
    source_index_free(&idx);
    source_arena_free(&arena);
    modified = links = NULL;
    free(table);
    table = NULL;
    free(dirty);
    dirty = NULL;
    count = capacity = 0;
}

typedef struct Stamp Stamp;
struct Stamp {
    Stamp *next;
    struct stat st;
    char path[];
};
static Stamp *stamps;

static const char *remember(const char *dir, const char *name) {
    char path[SOURCE_PATH_MAX];
    if (!source_path_join_rel(dir, name, path, sizeof(path)))
        return NULL;
    for (Stamp *s = stamps; s; s = s->next)
        if (!strcmp(s->path, path))
            return s->path;
    Stamp *s = source_arena_alloc(&arena, sizeof(*s) + strlen(path) + 1, _Alignof(Stamp));
    if (!s)
        return NULL;
    *s = (Stamp){.next = stamps};
    strcpy(s->path, path);
    if (stat(path, &s->st) && errno != ENOENT)
        return NULL;
    stamps = s;
    return s->path;
}

static bool current(void) {
    for (Stamp *s = stamps; s; s = s->next) {
        struct stat st = {0}, *old = &s->st;
        if (stat(s->path, &st) && errno != ENOENT)
            return false;
        if (S_ISDIR(old->st_mode) && st.st_dev == old->st_dev && st.st_ino == old->st_ino)
            continue;
        if (st.st_dev != old->st_dev || st.st_ino != old->st_ino || st.st_size != old->st_size ||
            st.st_mtime != old->st_mtime || st.st_ctime != old->st_ctime)
            return false;
#ifdef __APPLE__
        if (st.st_mtimespec.tv_nsec != old->st_mtimespec.tv_nsec ||
            st.st_ctimespec.tv_nsec != old->st_ctimespec.tv_nsec)
            return false;
#else
        if (st.st_mtim.tv_nsec != old->st_mtim.tv_nsec || st.st_ctim.tv_nsec != old->st_ctim.tv_nsec)
            return false;
#endif
    }
    return true;
}

static bool raw_attributes(const char *path) {
    struct stat st;
    if (lstat(path, &st))
        return errno == ENOENT;
    uint8_t *data;
    size_t len;
    if (!S_ISREG(st.st_mode) || source_read_entire_file(path, &data, &len))
        return false;
    const char *text = (const char *)data;
    bool ok = !memchr(data, 0, len) && !strstr(text, "working-tree-encoding") &&
              !strstr(text, "filter=") && !strstr(text, "eol=");
    free(data);
    return ok;
}

static const char *remember_config_path(const char *dir, const char *value) {
    if (!strncmp(value, "~/", 2)) {
        const char *home = source_getenv_nonempty("HOME");
        return home ? remember(home, value + 2) : NULL;
    }
    if (*value == '~' || !strncmp(value, "%(prefix)/", 10))
        return NULL;
    return remember(dir, value);
}

static bool remember_origin(const char *origin, const char *key, const char *value) {
    if (strncmp(origin, "file:", 5))
        return !strcmp(origin, "command line:");
    const char *path = remember(root, origin + 5);
    if (!path)
        return false;
    bool include = !strcmp(key, "include.path") ||
                   (!strncmp(key, "includeif.", 10) && !strcmp(strrchr(key, '.'), ".path"));
    if (!include || !value || !*value)
        return true;
    char dir[SOURCE_PATH_MAX];
    return !source_path_dirname(path, dir, sizeof(dir)) && remember_config_path(dir, value);
}

static bool parse_config(source_buf *list) {
    if (list->len && list->data[list->len - 1])
        return false;
    source_config_init(&cfg);
    untracked = 'm';
    default_order = true;
    const char *excludes = NULL;
    bool attributes = false;
    for (size_t i = 0; i < list->len;) {
        const char *origin = list->data + i;
        i += strlen(origin) + 1;
        if (i >= list->len)
            return false;
        char *key = list->data + i;
        i += strlen(key) + 1;
        char *value = strchr(key, '\n');
        if (value)
            *value++ = 0;
        if (!remember_origin(origin, key, value))
            return false;
        if (!strcmp(key, "core.filemode"))
            cfg.file_mode = source_config_parse_bool(value, true);
        else if (!strcmp(key, "core.sparsecheckout"))
            cfg.sparse_checkout = source_config_parse_bool(value, true);
        else if (!strcmp(key, "core.autocrlf"))
            cfg.autocrlf = source_config_parse_bool(value, true);
        else if (!strcmp(key, "core.fsmonitor"))
            cfg.has_fsmonitor = source_config_parse_bool(value, true);
        else if (!strcmp(key, "core.excludesfile"))
            excludes = value;
        else if (!strcmp(key, "core.attributesfile"))
            attributes = value && *value;
        else if (!strcmp(key, "extensions.refstorage"))
            cfg.has_reftable = !value || !source_str_eq_ci(value, "files");
        else if (!strcmp(key, "extensions.objectformat")) {
            if (!value || (!source_str_eq_ci(value, "sha1") && !source_str_eq_ci(value, "sha256")))
                return false;
            cfg.hash_alg = source_str_eq_ci(value, "sha256") ? SOURCE_HASH_SHA256 : SOURCE_HASH_SHA1;
        } else if (!strcmp(key, "status.showuntrackedfiles")) {
            if (value && !strcmp(value, "all"))
                untracked = 'a';
            else if (value && !strcmp(value, "normal"))
                untracked = 'm';
            else {
                int show = source_parse_git_bool(value, false);
                untracked = show < 0 ? 0 : show ? 'm' : 'n';
            }
        } else if (!strcmp(key, "diff.orderfile"))
            default_order = false;
        else if (!strncmp(key, "filter.", 7) && value && *value) {
            const char *action = strrchr(key, '.') + 1;
            if (!strcmp(action, "clean") || !strcmp(action, "smudge") || !strcmp(action, "process"))
                return false;
        }
    }
    return untracked && !cfg.sparse_checkout && !cfg.autocrlf && !cfg.has_fsmonitor &&
           !cfg.has_reftable && !attributes && (!excludes || !*excludes || remember_config_path(root, excludes));
}

static bool metadata(void) {
    const char *git = repo.git_dir, *common = repo.common_dir, *home = getenv("HOME");
    char ref[SOURCE_PATH_MAX], branch[SOURCE_PATH_MAX], file[SOURCE_PATH_MAX];
    struct stat st;
    const char *attrs = remember(common, "info/attributes");
    if (!attrs || !raw_attributes(attrs) || !raw_attributes(".gitattributes") ||
        !remember(git, "HEAD") || !remember(git, "config.worktree") || !remember(common, "config") ||
        !remember(common, "packed-refs") || !remember(common, "info/exclude") ||
        !remember(root, ".git") || !remember(root, ".gitignore") || (home && !remember(home, ".gitconfig")) ||
        (source_joined_stat(common, "reftable", &st, true) && S_ISDIR(st.st_mode)))
        return false;
    if (source_read_head_symref(git, branch, sizeof(branch), ref, sizeof(ref)) && !remember(common, ref))
        return false;
    const char *names[] = {"ignore", "attributes", "config"};
    for (size_t i = 0; i < 3; i++)
        if (source_xdg_git_path(names[i], file, sizeof(file)) &&
            (!remember(root, file) || (i == 1 && !raw_attributes(file))))
            return false;
    const char *args[] = {"config", "--null", "--list", "--show-origin", NULL};
    source_buf list = {0};
    bool ok = !source_run_git_capture(NULL, args, true, &list) && parse_config(&list);
    source_buf_free(&list);
    return ok;
}

static void track_links(Path *p, const struct stat *st) {
    if (st->st_nlink > 1 && !p->linked) {
        p->linked = true;
        p->recheck = links;
        links = p;
    }
}

static bool snapshot(void) {
    clear_snapshot();
    source_arena_init(&arena, 65536);
    stamps = NULL;
    if (source_repo_discover(NULL, &repo) || strcmp(repo.top_level, root))
        return false;
    const char *index_path = remember(repo.git_dir, "index");
    if (!index_path || !metadata() || source_index_read(index_path, cfg.hash_alg, &idx) ||
        idx.has_split_or_sparse || idx.has_unmerged)
        return false;
    buckets = idx.count * 2 + 1021;
    table = calloc(buckets, sizeof(*table));
    if (!table)
        return false;
    for (size_t i = 0; i < idx.count; i++) {
        source_index_entry *e = &idx.entries[i];
        if (e->mode == 0160000 || e->ext_flags || (e->flags & SOURCE_CE_VALID))
            return false;
        Path *p = lookup(e->path);
        if (!p)
            return false;
        p->entry = e;
        struct stat st;
        if (!lstat(e->path, &st))
            track_links(p, &st);
        else {
            const char *base = strrchr(e->path, '/');
            if (errno != ENOENT || !strcmp(base ? base + 1 : e->path, ".gitattributes"))
                return false;
        }
        for (char *s = strchr(p->name, '/'); s; s = strchr(s + 1, '/')) {
            char c = s[1];
            s[1] = 0;
            Path *parent = lookup(p->name);
            s[1] = c;
            if (!parent)
                return false;
            if (!parent->directory) {
                char path[SOURCE_PATH_MAX];
                if (source_path_join(path, sizeof(path), parent->name, ".gitattributes") ||
                    !raw_attributes(path))
                    return false;
                parent->directory = true;
            }
        }
    }
    const char *args[] = {"--no-optional-locks", "status", "--porcelain=v1", "-z", "-uall", NULL};
    source_buf b = {0};
    bool ok = !source_run_git_capture(NULL, args, true, &b);
    for (size_t i = 0; ok && i < b.len;) {
        char *r = b.data + i;
        size_t n = strlen(r);
        if (n < 4 || strchr("RC", r[0]) || strchr("RC", r[1])) {
            ok = false;
            break;
        }
        Path *p = lookup(r + 3);
        ok = p && !p->slot && mark(p, r[0], r[1]);
        i += n + 1;
    }
    source_buf_free(&b);
    return ok;
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static source_buf pending;
static bool lost, rebuild;

void status_event(const char *path, int directory) {
    if (path && !strncmp(path, ".git/", 5))
        return;
    pthread_mutex_lock(&lock);
    if (!path || pending.len > 8388608)
        lost = true;
    else if (directory || !strcmp(path, ".git") || strstr(path, ".gitignore") ||
             strstr(path, ".gitattributes"))
        rebuild = true;
    else if (!rebuild && source_buf_append(&pending, path, strlen(path) + 1))
        lost = true;
    pthread_mutex_unlock(&lock);
}

static bool refresh(const char *name) {
    Path *p = lookup(name);
    struct stat st;
    if (!p)
        return false;
    if (!p->entry && p->x != ' ' && p->x != '?')
        return false;
    if (lstat(name, &st)) {
        if (errno != ENOENT)
            return false;
        return mark(p, p->entry ? p->x : ' ', p->entry ? 'D' : ' ');
    }
    if (!p->entry) {
        if (*name == ':')
            return false;
        if (S_ISDIR(st.st_mode))
            return false;
        const char *args[] = {"check-ignore", "--no-index", "-q", "--", name, NULL};
        int rc = source_run_git_capture(NULL, args, true, NULL);
        return rc == 0 ? mark(p, ' ', ' ') : rc == 1 && mark(p, '?', '?');
    }
    const source_index_entry *e = p->entry;
    if (!S_ISREG(st.st_mode) || (e->mode & 0170000) != 0100000)
        return false;
    track_links(p, &st);
    bool changed = cfg.file_mode && ((e->mode ^ st.st_mode) & 0100);
    if (!changed) {
        int fd = open(name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0)
            return false;
        source_oid oid;
        int rc = source_hash_file_as_blob(cfg.hash_alg, fd, (uint64_t)st.st_size, false, &oid);
        close(fd);
        if (rc)
            return false;
        changed = !source_oid_eq(&oid, &e->oid);
    }
    return mark(p, p->x, changed ? 'M' : ' ');
}

static bool reconcile(void) {
    if (monitor_flush())
        return false;
    pthread_mutex_lock(&lock);
    source_buf events = pending;
    pending = (source_buf){0};
    bool failed = lost, reset = rebuild;
    rebuild = false;
    pthread_mutex_unlock(&lock);
    bool ok = !failed;
    if (ok && (reset || !current())) {
        ok = snapshot() && current();
    } else if (ok) {
        for (Path *p = links; ok && p; p = p->recheck)
            ok = refresh(p->name);
        for (size_t i = 0; ok && i < events.len; i += strlen(events.data + i) + 1)
            ok = refresh(events.data + i);
        if (ok && (events.len || links))
            ok = current();
    }
    source_buf_free(&events);
    return ok;
}

static int compare(const void *a, const void *b) {
    const Path *p = *(Path *const *)a, *q = *(Path *const *)b;
    if ((p->x == '?') != (q->x == '?'))
        return p->x == '?' ? 1 : -1;
    return strcmp(p->name, q->name);
}

static bool render(char mode, source_buf *out) {
    bool names = mode == 'l';
    if (names && modified && modified->modified && !default_order)
        return false;
    if (mode == 'd' || (names && (!modified || !modified->modified))) {
        for (Path *p = modified; p; p = p->modified)
            if (source_buf_append(out, p->name, strlen(p->name) + 1))
                return false;
        return true;
    }
    if (!ordered && count > 1) {
        qsort(dirty, count, sizeof(*dirty), compare);
        for (size_t i = 0; i < count; i++)
            dirty[i]->slot = i + 1;
    }
    ordered = true;
    Path *previous = NULL;
    for (size_t i = 0; i < count; i++) {
        Path *p = dirty[i];
        if (names) {
            if (p->link && source_buf_append(out, p->name, strlen(p->name) + 1))
                return false;
            continue;
        }
        if (p->x == '?') {
            if (!mode)
                mode = untracked;
            if (mode == 'n')
                continue;
            if (mode != 'a') {
                for (char *s = strchr(p->name, '/'); s; s = strchr(s + 1, '/')) {
                    char c = s[1];
                    s[1] = 0;
                    Path *dir = lookup(p->name);
                    s[1] = c;
                    if (!dir)
                        return false;
                    if (!dir->directory) {
                        p = dir;
                        break;
                    }
                }
                if (p == previous)
                    continue;
                previous = p;
            }
        }
        for (const unsigned char *s = (const unsigned char *)p->name; *s; s++)
            if (*s <= 32 || *s >= 127 || *s == '"' || *s == '\\')
                return false;
        if (source_buf_appendf(out, "%c%c %s", dirty[i]->x, dirty[i]->y, p->name) ||
            source_buf_append_ch(out, 0))
            return false;
    }
    return true;
}

static bool peer_ok(int fd) {
#ifdef __linux__
    struct ucred peer;
    socklen_t len = sizeof(peer);
    return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) && peer.uid == geteuid();
#else
    uid_t uid;
    gid_t gid;
    return !getpeereid(fd, &uid, &gid) && uid == geteuid();
#endif
}

static void serve(int listener, const char *runtime, const char *socket_path) {
    signal(SIGPIPE, SIG_IGN);
    fcntl(listener, F_SETFD, FD_CLOEXEC);
    bool ready = !monitor_start(root, runtime) && snapshot();
    struct pollfd poller = {.fd = listener, .events = POLLIN};
    while (poll(&poller, 1, 300000) > 0) {
        int fd = accept(listener, NULL, NULL);
        if (fd < 0)
            break;
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        char mode;
        source_buf out = {0};
        struct timeval timeout = {.tv_sec = 1};
        bool timed = !setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        timeout.tv_sec = 5;
        if (timed && !setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) &&
            peer_ok(fd) && read(fd, &mode, 1) == 1) {
            ready = ready && reconcile();
            if (ready && render(mode, &out) && !source_write_all(fd, &out.len, sizeof(out.len)))
                source_write_all(fd, out.data, out.len);
        }
        source_buf_free(&out);
        close(fd);
        if (!ready)
            break;
    }
    unlink(socket_path);
    close(listener);
    monitor_stop();
    source_buf_free(&pending);
    clear_snapshot();
}

static void close_inherited(void) {
#ifdef __linux__
    DIR *dir = opendir("/proc/self/fd");
#else
    DIR *dir = opendir("/dev/fd");
#endif
    if (dir) {
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(dir);
            if (!entry) {
                bool done = !errno;
                closedir(dir);
                if (done)
                    return;
                break;
            }
            int fd = atoi(entry->d_name);
            if (fd > 3 && fd != dirfd(dir))
                close(fd);
        }
    }
    int limit = getdtablesize();
    for (int fd = 4; fd < limit; fd++)
        close(fd);
}

static int launch(const struct sockaddr_un *addr, const char *runtime) {
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0)
        return -1;
    unlink(addr->sun_path);
    if (bind(listener, (const struct sockaddr *)addr, sizeof(*addr)) || listen(listener, 64)) {
        close(listener);
        return -1;
    }
    pid_t pid = fork();
    if (!pid) {
        if (setsid() < 0 || dup2(listener, 3) < 0)
            _exit(1);
        close_inherited();
        int null = open("/dev/null", O_RDWR);
        for (int i = 0; i < 3; i++)
            if (dup2(null, i) < 0)
                _exit(1);
        close(null);
        serve(3, runtime, addr->sun_path);
        _exit(0);
    }
    close(listener);
    return pid < 0 ? -1 : 0;
}

static bool query(char mode, source_buf *out) {
    if (!getcwd(root, sizeof(root)) || access(".git", F_OK))
        return false;
    char dir[64], hex[65];
    snprintf(dir, sizeof(dir), "/tmp/source-status-%u", (unsigned)geteuid());
    struct stat st;
    if ((mkdir(dir, 0700) && errno != EEXIST) || lstat(dir, &st) || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 077))
        return false;
    source_oid key;
    source_hash_ctx hash;
    source_hash_init(&hash, SOURCE_HASH_SHA256, false);
    const char *identity[] = {"status-v3", root, getenv("HOME"), getenv("XDG_CONFIG_HOME"),
                              getenv("GIT_CONFIG_NOSYSTEM")};
    for (size_t i = 0; i < sizeof(identity) / sizeof(*identity); i++) {
        const char *s = identity[i] ? identity[i] : "";
        source_hash_update(&hash, s, strlen(s) + 1);
    }
    if (stat(".", &st))
        return false;
    source_hash_update(&hash, &st.st_dev, sizeof(st.st_dev));
    source_hash_update(&hash, &st.st_ino, sizeof(st.st_ino));
    if (source_hash_final(&hash, &key))
        return false;
    source_oid_to_hex(&key, hex);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%.32s", dir, hex);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return false;
    bool ok = !connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (!ok && (errno == ENOENT || errno == ECONNREFUSED)) {
        int guard = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (guard >= 0) {
            if (!flock(guard, LOCK_EX)) {
                ok = !connect(fd, (struct sockaddr *)&addr, sizeof(addr));
                if (!ok && (errno == ENOENT || errno == ECONNREFUSED))
                    ok = !launch(&addr, dir) && !connect(fd, (struct sockaddr *)&addr, sizeof(addr));
            }
            close(guard);
        }
    }
    size_t n;
    ok = ok && peer_ok(fd) && send(fd, &mode, 1, MSG_NOSIGNAL) == 1 &&
         recv(fd, &n, sizeof(n), MSG_WAITALL) == sizeof(n) && n < 67108864 &&
         (!n || (!source_buf_reserve(out, n) && recv(fd, out->data, n, MSG_WAITALL) == (ssize_t)n &&
                 !out->data[n - 1]));
    close(fd);
    if (ok)
        out->len = n;
    return ok;
}

static int show_status(source_buf *out, bool json) {
    if (json)
        putchar('[');
    for (size_t i = 0; i < out->len;) {
        char *r = out->data + i;
        size_t n = strlen(r);
        if (n < 4)
            return 1;
        if (!json)
            puts(r);
        else {
            source_buf b = {0};
            source_json_append_escaped(&b, r + 3);
            printf("%s{\"status\":\"%.2s\",\"path\":%s", i ? "," : "", r, b.data);
            if (strchr("RC", r[0]) || strchr("RC", r[1])) {
                i += n + 1;
                if (i >= out->len) {
                    source_buf_free(&b);
                    return 1;
                }
                source_buf_reset(&b);
                source_json_append_escaped(&b, out->data + i);
                printf(",\"from\":%s", b.data);
                n = strlen(out->data + i);
            }
            putchar('}');
            source_buf_free(&b);
        }
        i += n + 1;
    }
    if (json)
        puts("]");
    return ferror(stdout) ? 1 : 0;
}

static int run_diff(char **args, source_buf *out) {
    if (!out->len)
        return 0;
    size_t n = 0;
    bool names = args[1] && !strcmp(args[1], "--name-only");
    for (size_t i = 0; i < out->len; i++) {
        unsigned char c = (unsigned char)out->data[i];
        if (!c)
            n++;
        else if (c < 32 || c >= 127 || c == '"' || c == '\\')
            names = false;
    }
    if (names) {
        for (size_t i = 0; i < out->len; i++)
            if (!out->data[i])
                out->data[i] = '\n';
        return source_write_all(STDOUT_FILENO, out->data, out->len) ? 1 : 0;
    }
    char **v = calloc(n + 6, sizeof(*v));
    if (!v)
        return -1;
    v[0] = "git";
    v[1] = "--literal-pathspecs";
    v[2] = "diff";
    size_t j = 3;
    if (args[1])
        v[j++] = args[1];
    v[j++] = "--";
    for (size_t i = 0; i < out->len; i += strlen(out->data + i) + 1)
        v[j++] = out->data + i;
    execvp("git", v);
    free(v);
    return -1;
}

static bool safe_config(void) {
    if (getenv("GIT_CONFIG") || getenv("GIT_CONFIG_GLOBAL") || getenv("GIT_CONFIG_SYSTEM") ||
        getenv("GIT_CONFIG_PARAMETERS"))
        return false;
    const char *count_env = getenv("GIT_CONFIG_COUNT");
    if (!count_env)
        return true;
    long n = strtol(count_env, NULL, 10);
    if (n < 0 || n > 64)
        return false;
    for (long i = 0; i < n; i++) {
        char key[64];
        snprintf(key, sizeof(key), "GIT_CONFIG_KEY_%ld", i);
        const char *s = getenv(key);
        if (!s || (strcmp(s, "gc.auto") && strcmp(s, "maintenance.auto")))
            return false;
    }
    return true;
}

int main(int argc, char **argv) {
    int i = 1;
    while (i < argc && !strncmp(argv[i], "-C", 2))
        i += argv[i][2] ? 1 : 2;
    if (i >= argc || (strcmp(argv[i], "status") && strcmp(argv[i], "diff")))
        return source_fetch_main(argc, argv);
    for (int j = 1; j < i; j++) {
        char *dir = argv[j] + 2;
        if (!*dir)
            dir = argv[++j];
        if (*dir && chdir(dir))
            return 128;
    }
    char **args = argv + i;
    args[-1] = "git";
    bool diff = !strcmp(*args, "diff"), json = false, fast = true;
    char mode = diff ? 'd' : 0;
    for (int j = 1; args[j]; j++) {
        char *s = args[j];
        if (diff) {
            if (j > 1 || (strcmp(s, "--stat") && strcmp(s, "--name-only")))
                fast = false;
            else if (!strcmp(s, "--name-only"))
                mode = 'l';
        } else if (!strcmp(s, "--json"))
            json = true;
        else if (!strcmp(s, "-uno"))
            mode = 'n';
        else if (!strcmp(s, "-uall") || !strcmp(s, "-u"))
            mode = 'a';
        else if (!strcmp(s, "-unormal"))
            mode = 'm';
        else if (strcmp(s, "--short") && strcmp(s, "-s") && strcmp(s, "--porcelain") &&
                 strcmp(s, "--porcelain=v1"))
            fast = false;
    }
    source_buf out = {0};
    if (json && !fast) {
        fputs("src status: --json does not support these options or pathspecs\n", stderr);
        return 129;
    }
    if (diff && getenv("GIT_GLOB_PATHSPECS"))
        fast = false;
    if (fast && !getenv("GIT_DIR") && !getenv("GIT_WORK_TREE") && !getenv("GIT_INDEX_FILE") &&
        !getenv("GIT_COMMON_DIR") && safe_config() && query(mode, &out)) {
        int rc = diff ? run_diff(args, &out) : show_status(&out, json);
        source_buf_free(&out);
        if (rc >= 0)
            return rc;
    }
    source_buf_free(&out);
    if (json) {
        const char *v[] = {"status", "--porcelain=v1", "-z",
                           mode == 'n'   ? "-uno"
                           : mode == 'a' ? "-uall"
                           : mode == 'm' ? "-unormal"
                                         : NULL,
                           NULL};
        int rc = source_run_git_capture(NULL, v, false, &out);
        if (!rc)
            rc = show_status(&out, true);
        source_buf_free(&out);
        return rc;
    }
    if (!diff && !args[1])
        execlp("git", "git", "status", "--short", (char *)NULL);
    execvp("git", args - 1);
    return 127;
}
