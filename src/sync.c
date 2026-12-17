#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "hash.h"
#include "switch.h"
#include "refs.h"
#include "worktree.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { ERROR, UNCHANGED, FETCHED, DELEGATE };
typedef struct {
    uint64_t generation, started, finished;
    int32_t status, outcome;
    char oid[65];
    uint8_t reserved[7];
} Result;
typedef struct {
    char branch[1024];
    bool short_name;
} Query;
static Query query;
static cleft_repo repo;
static cleft_hash_alg alg;
static char *remote, *url, *format, *tracking, *head, *result_path;
static char **fetch_args;
static bool no_write, no_tags, json;
static char *host, *port, *command, *control;
static int lock_fd = -1;
static uint64_t start;

typedef struct Allocation {
    struct Allocation *next;
    char *value;
} Allocation;
static Allocation *arena;
static cleft_buf config_output;

static void free_arena(void) {
    cleft_buf_free(&config_output);
    while (arena) {
        Allocation *item = arena;
        arena = item->next;
        free(item->value);
        free(item);
    }
}
[[noreturn]] static void child_exit(int status) {
    free_arena();
    _exit(status);
}
[[noreturn]] static void fail(void) {
    free_arena();
    exit(1);
}
static char *own(char *s) {
    if (!s)
        fail();
    Allocation *item = malloc(sizeof(*item));
    if (!item) {
        free(s);
        fail();
    }
    *item = (Allocation){arena, s};
    arena = item;
    return s;
}
static uint64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}
static char *str(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static char *str(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *s;
    int n = vasprintf(&s, fmt, ap);
    va_end(ap);
    return own(n < 0 ? NULL : s);
}
static bool eq(const char *a, const char *b) { return a && b && !strcmp(a, b); }
static void digest(char *out, const char *s) {
    cleft_oid oid;
    if (cleft_hash_buffer(CLEFT_HASH_SHA256, s, strlen(s), &oid))
        fail();
    cleft_oid_to_hex(&oid, out);
}
static bool receive(int fd, void *data, size_t size) {
    char *p = data;
    while (size) {
        struct pollfd f = {fd, POLLIN, 0};
        if (poll(&f, 1, 30000) <= 0)
            return false;
        ssize_t n = read(fd, p, size);
        if (n <= 0)
            return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}
static bool send_text(int fd, const char *s) { return !cleft_write_all(fd, s, strlen(s)); }
static bool packet(int fd, const char *s) {
    char header[5];
    size_t n = strlen(s) + 4;
    if (n > 65520)
        return false;
    snprintf(header, sizeof(header), "%04x", (unsigned)n);
    return send_text(fd, header) && send_text(fd, s);
}
static char line[65521];
static int read_packet(int fd, bool advertisement) {
    char h[5] = {0};
    if (!receive(fd, h, 4))
        return -1;
    if (strspn(h, "0123456789abcdefABCDEF") != 4)
        return -2;
    int n = (int)strtol(h, NULL, 16);
    if (n <= 2)
        return n;
    if (n <= 4 || n > 65520)
        return -2;
    n -= 4;
    if (!receive(fd, line, (size_t)n))
        return -1;
    if (!advertisement && memchr(line, 0, (size_t)n))
        return -2;
    if (line[n - 1] == '\n')
        n--;
    line[n] = 0;
    return strchr(line, '\n') ? -2 : 4 + n;
}
static bool helper_line(int fd) {
    for (size_t i = 0; i < sizeof(line); i++) {
        if (!receive(fd, line + i, 1))
            return false;
        if (line[i] == '\n') {
            line[i] = 0;
            return true;
        }
    }
    return false;
}
static pid_t child;
static int stream = -1;
static int connect_helper(void) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair))
        return -1;
    child = fork();
    if (!child) {
        dup2(pair[1], 0);
        dup2(pair[1], 1);
        close(pair[0]);
        close(pair[1]);
        signal(SIGPIPE, SIG_DFL);
        if (host) {
            setenv("GIT_PROTOCOL", "version=2", 1);
            execlp("ssh", "ssh", "-oControlMaster=auto", "-oControlPersist=120", control,
                   "-oSendEnv=GIT_PROTOCOL", port, "--", host, command, (char *)NULL);
        } else
            execlp("git", "git", "-c", "protocol.version=2",
                   !strncmp(url, "https:", 6) ? "remote-https" : "remote-http", remote, url, (char *)NULL);
        child_exit(127);
    }
    close(pair[1]);
    stream = pair[0];
    if (child < 0)
        return -1;
    if (!host) {
        bool supported = false;
        if (!send_text(stream, "capabilities\n"))
            return -1;
        do {
            if (!helper_line(stream))
                return -1;
            if (eq(line, "stateless-connect"))
                supported = true;
        } while (*line);
        if (!supported)
            return DELEGATE;
        if (!send_text(stream, "stateless-connect git-upload-pack\n") || !helper_line(stream))
            return -1;
        if (*line)
            return DELEGATE;
    }
    int n = read_packet(stream, true);
    if (n < 0)
        return n;
    if (n != 4 + (int)strlen("version 2") || !eq(line, "version 2"))
        return DELEGATE;
    bool refs = false, match = eq(format, "sha1");
    while ((n = read_packet(stream, false)) > 4) {
        if (eq(line, "ls-refs") || !strncmp(line, "ls-refs=", 8))
            refs = true;
        if (!strncmp(line, "object-format=", 14))
            match = eq(line + 14, format);
    }
    if (n)
        return n < 0 ? n : -2;
    return refs && match ? 0 : DELEGATE;
}
static bool valid_oid(const char *s) {
    size_t len = eq(format, "sha256") ? 64 : 40;
    return s && strlen(s) == len && strspn(s, "0123456789abcdef") == len && strspn(s, "0") != len;
}
static int lookup(const Query *q, char *oid) {
    if (stream < 0) {
        int rc = connect_helper();
        if (rc)
            return rc;
    }
    char fmt[32], branch[1100], tag[1100], other[1100], prefix[1150];
    snprintf(fmt, sizeof(fmt), "object-format=%s\n", format);
    snprintf(branch, sizeof(branch), "refs/heads/%s", q->branch);
    snprintf(tag, sizeof(tag), "refs/tags/%s", q->branch);
    snprintf(other, sizeof(other), "refs/%s", q->branch);
    snprintf(prefix, sizeof(prefix), "ref-prefix %s\n", branch);
    if (!packet(stream, "command=ls-refs\n") || !packet(stream, fmt) || !send_text(stream, "0001") ||
        !packet(stream, "symrefs\n") || !packet(stream, "peel\n") || !packet(stream, prefix))
        return -1;
    if (q->short_name) {
        snprintf(prefix, sizeof(prefix), "ref-prefix %s\n", tag);
        if (!packet(stream, prefix))
            return -1;
        snprintf(prefix, sizeof(prefix), "ref-prefix %s\n", other);
        if (!packet(stream, prefix))
            return -1;
    }
    if (!send_text(stream, "0000"))
        return -1;
    bool ambiguous = false;
    *oid = 0;
    int n;
    while ((n = read_packet(stream, false)) > 4) {
        char *ref = strchr(line, ' ');
        if (!ref)
            return -2;
        *ref++ = 0;
        if (eq(line, "ERR"))
            return -1;
        if (!valid_oid(line) && !eq(line, "unborn"))
            return -2;
        char *attr = strchr(ref, ' ');
        if (attr)
            *attr = 0;
        if (!*ref)
            return -2;
        if (q->short_name && (eq(ref, tag) || eq(ref, other)))
            ambiguous = true;
        if (eq(ref, branch)) {
            if (*oid || attr || eq(line, "unborn"))
                ambiguous = true;
            else
                strcpy(oid, line);
        }
    }
    if (n)
        return n < 0 ? n : -2;
    if (!host && (n = read_packet(stream, false)) != 2)
        return n < 0 ? n : -2;
    return ambiguous || !*oid ? DELEGATE : UNCHANGED;
}
static void disconnect_helper(void) {
    if (stream >= 0)
        close(stream);
    stream = -1;
    if (child > 0) {
        kill(child, SIGTERM);
        waitpid(child, NULL, 0);
        child = 0;
    }
}
static bool same_user(int fd) {
#ifdef __linux__
    struct ucred peer;
    socklen_t len = sizeof(peer);
    return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) && len == sizeof(peer) &&
           peer.uid == geteuid();
#else
    uid_t uid;
    gid_t gid;
    return !getpeereid(fd, &uid, &gid) && uid == geteuid();
#endif
}
static void serve(int listener, const char *dir, const char *path) {
    setsid();
    int nullfd = open("/dev/null", O_RDWR);
    for (int i = 0; i < 3; i++)
        dup2(nullfd, i);
    close(nullfd);
    fcntl(listener, F_SETFD, FD_CLOEXEC);
    struct pollfd p = {listener, POLLIN, 0};
    int guard = open(dir, O_RDONLY | O_DIRECTORY);
    if (guard < 0)
        child_exit(1);
    fcntl(guard, F_SETFD, FD_CLOEXEC);
    int timeout = 120000;
    for (;;) {
        if (poll(&p, 1, timeout) <= 0) {
            if (flock(guard, LOCK_EX))
                break;
            if (poll(&p, 1, 0) <= 0) {
                unlink(path);
                break;
            }
            flock(guard, LOCK_UN);
        }
        int fd = accept(listener, NULL, NULL);
        if (fd < 0)
            break;
        if (!same_user(fd)) {
            close(fd);
            continue;
        }
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        Query q;
        if (receive(fd, &q, sizeof(q)) && !q.branch[sizeof(q.branch) - 1] && !strpbrk(q.branch, "\r\n")) {
            char reply[66] = {0};
            for (int i = 0; i < 2; i++) {
                int rc = lookup(&q, reply + 1);
                if (host || rc != UNCHANGED)
                    disconnect_helper();
                if (rc == -1)
                    continue;
                reply[0] = (char)(rc < 0 ? ERROR : rc);
                break;
            }
            cleft_write_all(fd, reply, sizeof(reply));
        }
        close(fd);
        timeout = stream < 0 ? 0 : 120000;
    }
    close(guard);
    disconnect_helper();
    child_exit(0);
}
static int broker(const char *key, char *oid) {
    const char *base = getenv("XDG_RUNTIME_DIR");
    if (!base || !*base)
        base = getenv("TMPDIR");
    if (!base || *base != '/' ||
        strlen(base) + (host ? 76 : 44) >= sizeof(((struct sockaddr_un *)0)->sun_path))
        base = "/tmp";
    char *dir = str("%s/cleft-%u", base, (unsigned)getuid());
    struct stat st;
    if ((mkdir(dir, 0700) && errno != EEXIST) || lstat(dir, &st) || !S_ISDIR(st.st_mode) ||
        st.st_uid != getuid() || (st.st_mode & 077))
        return ERROR;
    control = str("-oControlPath=%s/ssh-%.32s", dir, key);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%.24s", dir, key) >= (int)sizeof(addr.sun_path))
        return ERROR;
    int guard = open(dir, O_RDONLY | O_DIRECTORY);
    if (guard < 0 || flock(guard, LOCK_EX))
        return ERROR;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return ERROR;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr))) {
        if (errno != ENOENT && errno != ECONNREFUSED)
            return ERROR;
        unlink(addr.sun_path);
        int listener = socket(AF_UNIX, SOCK_STREAM, 0);
        if (listener < 0 || bind(listener, (struct sockaddr *)&addr, sizeof(addr)) || listen(listener, 64))
            return ERROR;
        pid_t pid = fork();
        if (!pid) {
            if (dup2(listener, 3) < 0)
                child_exit(1);
#ifdef __linux__
            if (close_range(4, ~0U, 0))
                child_exit(1);
#else
            long limit = sysconf(_SC_OPEN_MAX);
            if (limit < 0)
                child_exit(1);
            for (int i = 4; i < limit; i++)
                close(i);
#endif
            serve(3, dir, addr.sun_path);
        }
        close(listener);
        if (pid < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr)))
            return ERROR;
    }
    close(guard);
    char reply[66];
    bool ok = !cleft_write_all(fd, &query, sizeof(query)) && receive(fd, reply, sizeof(reply));
    close(fd);
    if (!ok || reply[65])
        return ERROR;
    if (reply[0] == DELEGATE)
        return DELEGATE;
    if (reply[0] != UNCHANGED || !valid_oid(reply + 1))
        return ERROR;
    strcpy(oid, reply + 1);
    return UNCHANGED;
}

static bool transport(const char *policy, bool custom_ssh) {
    if (strpbrk(url, "\r\n?#"))
        return false;
    if (!strncmp(url, "https://", 8) || !strncmp(url, "http://", 7))
        return !strchr(url, '@');
    const char *allowed = getenv("GIT_ALLOW_PROTOCOL");
    if ((allowed && !strstr(str(":%s:", allowed), ":ssh:")) || (policy && !eq(policy, "always")) ||
        custom_ssh || getenv("GIT_SSH") || getenv("GIT_SSH_COMMAND") || getenv("GIT_SSH_VARIANT"))
        return false;
    bool uri = !strncmp(url, "ssh://", 6);
    if (!uri && strncmp(url, "git@", 4))
        return false;
    const char *begin = url + (uri ? 6 : 0);
    const char *path = strchr(begin, uri ? '/' : ':');
    if (!path)
        return false;
    host = own(strndup(begin, (size_t)(path - begin)));
    if (!uri)
        path++;
    char *colon = strchr(host, ':');
    port = "-oBatchMode=yes";
    if (colon) {
        *colon++ = 0;
        if (!*colon || strspn(colon, "0123456789") != strlen(colon))
            return false;
        port = str("-p%s", colon);
    }
    const char *safe = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";
    if (!*host || *host == '-' || strspn(host, str("%s@", safe)) != strlen(host) || !*path || *path == '-' ||
        strspn(path, str("%s/", safe)) != strlen(path))
        return false;
    command = str("git-upload-pack '%s'", path);
    return true;
}
static int delegate(void) {
    signal(SIGPIPE, SIG_DFL);
    if (!json) {
        free_arena();
        execvp("git", fetch_args);
        return 1;
    }
    cleft_buf output = {0};
    int rc = cleft_run_git_capture(NULL, (const char *const *)(fetch_args + 1), false, &output);
    cleft_buf_free(&output);
    if (rc < 0)
        rc = 1;
    printf("{\"outcome\":\"delegated\",\"exit_code\":%d}\n", rc);
    return rc;
}
enum tracking_mode { IGNORE_TRACKING, CHECK_TRACKING, READ_TRACKING };
static bool present(char *oid, enum tracking_mode mode) {
    cleft_oid id;
    if (mode != IGNORE_TRACKING) {
        char tip[65];
        if (cleft_refs_resolve_ref(repo.git_dir, repo.common_dir, alg, tracking, &id))
            return false;
        cleft_oid_to_hex(&id, tip);
        if (!valid_oid(tip) || (mode == CHECK_TRACKING && !eq(tip, oid)))
            return false;
        strcpy(oid, tip);
    } else if (cleft_oid_from_hex(oid, strlen(oid), alg, &id))
        return false;
    cleft_odb odb;
    if (cleft_odb_open(&odb, repo.common_dir, alg))
        return false;
    cleft_obj_type type;
    bool found = !cleft_odb_read_header(&odb, &id, &type) && type == CLEFT_OBJ_COMMIT;
    cleft_odb_close(&odb);
    return found;
}
static bool fetched_oid(char *oid) {
    if (no_write)
        return present(oid, READ_TRACKING);
    uint8_t prefix[sizeof(query.branch) + 96];
    size_t len = eq(format, "sha256") ? 64 : 40;
    char *marker = str("\t\tbranch '%s' of ", query.branch);
    size_t size = len + strlen(marker);
    if (cleft_read_prefix(head, prefix, size) != (ssize_t)size ||
        memcmp(prefix + len, marker, size - len))
        return false;
    memcpy(oid, prefix, len);
    oid[len] = 0;
    return valid_oid(oid) && present(oid, IGNORE_TRACKING);
}
static int update(Result *r, const char *key) {
    r->outcome = broker(key, r->oid);
    if (r->outcome == ERROR)
        return 1;
    if (r->outcome == DELEGATE)
        return 0;
    if (present(r->oid, CHECK_TRACKING))
        return 0;
    r->outcome = FETCHED;
    int rc = cleft_run_git(NULL, (const char *const *)(fetch_args + 1), NULL, NULL, NULL, 0);
    if (rc)
        return rc < 0 ? 1 : rc;
    return fetched_oid(r->oid) ? 0 : 1;
}
static Result previous(void) {
    Result r = {0};
    int fd = open(result_path, O_RDONLY | O_NOFOLLOW);
    if (fd >= 0) {
        if (read(fd, &r, sizeof(r)) != (ssize_t)sizeof(r) || r.oid[64] || r.outcome < ERROR ||
            r.outcome > DELEGATE)
            r = (Result){0};
        close(fd);
    }
    return r;
}
static int finish(Result r, bool shared) {
    if (r.outcome == DELEGATE)
        return delegate();
    int rc = r.status;
    enum tracking_mode mode = r.outcome == UNCHANGED ? CHECK_TRACKING : IGNORE_TRACKING;
    if (!rc && (!valid_oid(r.oid) || (shared && !present(r.oid, mode))))
        rc = 1;
    if (!rc && !no_write && (shared || r.outcome == UNCHANGED)) {
        if (host) {
            char *begin = url + (!strncmp(url, "ssh://", 6) ? 6 : 0);
            char *at = strrchr(begin, '@');
            if (at)
                memmove(begin, at + 1, strlen(at + 1) + 1);
        }
        size_t len = strlen(url);
        while (len && url[len - 1] == '/')
            url[--len] = 0;
        if (len >= 4 && eq(url + len - 4, ".git"))
            url[len - 4] = 0;
        char *data = str("%s\t\tbranch '%s' of %s\n", r.oid, query.branch, url);
        if (cleft_write_file_atomic(head, data, strlen(data), 0666))
            rc = 1;
    }
    if (rc && !no_write && cleft_write_file_atomic(head, "", 0, 0666))
        perror(head);
    if (lock_fd >= 0)
        close(lock_fd);
    if (rc && !json)
        fputs("cleft fetch failed\n", stderr);
    if (json)
        printf("{\"outcome\":\"%s\",\"shared\":%s,\"exit_status\":%d,\"elapsed_ns\":%llu,\"oid\":\"%s\"}\n",
               rc                       ? "error"
               : r.outcome == UNCHANGED ? "unchanged"
                                        : "fetched",
               shared ? "true" : "false", rc, (unsigned long long)(now() - start), rc ? "" : r.oid);
    return rc;
}
static bool configure(cleft_buf *config) {
    char *prefix = str("remote.%s.", remote);
    size_t len = strlen(prefix);
    char *expected = str("refs/heads/*:refs/remotes/%s/*", remote);
    const char *policy = NULL, *ssh_policy = NULL, *tagopt = NULL;
    bool custom_ssh = false, mapped = false, recurse = false, submodules = false;
    format = "sha1";
    if (!config->len || config->data[config->len - 1])
        return false;
    for (char *key = config->data, *next; key < config->data + config->len; key = next) {
        next = key + strlen(key) + 1;
        char *value = strchr(key, '\n');
        if (value)
            *value++ = 0;
        else
            value = "true";
        if (!strncmp(key, prefix, len)) {
            const char *name = key + len;
            if (eq(name, "url"))
                url = value;
            else if (eq(name, "fetch")) {
                if (!eq(value + (*value == '+'), expected))
                    return false;
                mapped = true;
            } else if (eq(name, "tagopt"))
                tagopt = value;
            else if (eq(name, "insteadof"))
                return false;
        } else if (!strncmp(key, "url.", 4) && eq(strrchr(key, '.'), ".insteadof"))
            return false;
        else if (eq(key, "fetch.recursesubmodules"))
            recurse = cleft_parse_git_bool(value, false) != 0;
        else if (eq(key, "submodule.recurse"))
            submodules = cleft_parse_git_bool(value, false) != 0;
        else if (eq(key, "protocol.ssh.allow"))
            ssh_policy = value;
        else if (eq(key, "protocol.allow"))
            policy = value;
        else if (eq(key, "core.sshcommand") || eq(key, "ssh.variant"))
            custom_ssh = true;
        else if (eq(key, "extensions.objectformat"))
            format = value;
        else if (eq(key, "extensions.refstorage") && !eq(value, "files"))
            return false;
    }
    if (!url || !mapped || recurse || submodules || (!no_tags && eq(tagopt, "--tags")) ||
        (!eq(format, "sha1") && !eq(format, "sha256")))
        return false;
    alg = eq(format, "sha256") ? CLEFT_HASH_SHA256 : CLEFT_HASH_SHA1;
    format = alg == CLEFT_HASH_SHA256 ? "sha256" : "sha1";
    url = own(strdup(url));
    return transport(ssh_policy ? ssh_policy : policy, custom_ssh);
}
static bool auth_context(char *out) {
    const char *args[] = {"config", "--null", "--list", NULL};
    if (cleft_run_git_capture(NULL, args, true, &config_output))
        return false;
    cleft_hash_ctx ctx;
    cleft_hash_init(&ctx, CLEFT_HASH_SHA256, false);
    cleft_hash_update(&ctx, config_output.data, config_output.len);
    bool supported = configure(&config_output);
    cleft_buf_free(&config_output);
    if (!supported)
        return false;
    static const char *const names[] = {
        "SSH_AUTH_SOCK", "GIT_SSH", "GIT_SSH_COMMAND", "GIT_ASKPASS", "SSH_ASKPASS",
        "GIT_CONFIG_PARAMETERS", "GIT_CONFIG_COUNT", "GIT_CONFIG_GLOBAL", "GIT_CONFIG_NOSYSTEM",
        "GIT_CONFIG_SYSTEM", "HOME", "XDG_CONFIG_HOME", "GIT_TERMINAL_PROMPT", "GIT_SSL_CERT",
        "GIT_ALLOW_PROTOCOL", "GIT_PROTOCOL_FROM_USER", "GIT_SSL_NO_VERIFY", "GIT_SSL_CAINFO",
        "GIT_SSL_CAPATH", "GIT_HTTP_EXTRAHEADER", "GH_TOKEN", "GITHUB_TOKEN",
        "GIT_SSL_KEY", "GIT_PROXY_COMMAND", "HTTPS_PROXY", "https_proxy", "http_proxy", NULL};
    for (size_t i = 0; names[i]; i++) {
        const char *value = getenv(names[i]);
        cleft_hash_update(&ctx, value ? "+" : "-", 1);
        if (value)
            cleft_hash_update(&ctx, value, strlen(value) + 1);
    }
    cleft_oid oid;
    if (cleft_hash_final(&ctx, &oid))
        return false;
    cleft_oid_to_hex(&oid, out);
    return true;
}
static int coordinate(const char *common) {
    char key[65], request[65], auth[65];
    if (!auth_context(auth))
        return delegate();
    digest(key, str("%s\n%s\n%s\n%s\n%s", common, remote, url, format, auth));
    digest(request, str("%s:%d:%d:%d:%s", key, query.short_name, no_tags, no_write, query.branch));
    char *dir = str("%s/cleft/fetch", common);
    if (cleft_mkdir_p(dir, 0700))
        return finish((Result){.status = 1}, false);
    result_path = str("%s/%s.result", dir, request);
    lock_fd = open(str("%s/%s.lock", dir, request), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock_fd < 0)
        return finish((Result){.status = 1}, false);
    Result before = previous();
    if (flock(lock_fd, LOCK_EX | LOCK_NB)) {
        if (errno != EWOULDBLOCK || flock(lock_fd, LOCK_SH))
            return finish((Result){.status = 1}, false);
        Result shared = previous();
        if (shared.generation > before.generation && shared.finished >= start)
            return finish(shared, true);
        if (flock(lock_fd, LOCK_UN) || flock(lock_fd, LOCK_EX))
            return finish((Result){.status = 1}, false);
    }
    Result current = previous();
    if (current.generation > before.generation && current.finished >= start)
        return finish(current, true);
    Result r = {.generation = current.generation + 1, .started = start};
    r.status = update(&r, key);
    r.finished = now();
    if (cleft_write_file_atomic(result_path, &r, sizeof(r), 0600))
        return finish((Result){.status = 1}, false);
    return finish(r, false);
}
static int run(int argc, char **argv) {
    start = now();
    int i = 1;
    while (i < argc && !strncmp(argv[i], "-C", 2)) {
        char *dir = argv[i] + 2;
        if (!*dir) {
            if (++i == argc)
                return 129;
            dir = argv[i];
        }
        if (*dir && chdir(dir))
            return 128;
        i++;
    }
    if (i < argc && eq(argv[i], "switch"))
        return cleft_cmd_switch(argc - i, argv + i);
    if (i == argc || !eq(argv[i], "fetch"))
        return 129;
    fetch_args = argv + i - 1;
    fetch_args[0] = "git";
    int out = 2, count = 0;
    char *ref = NULL;
    bool unsupported = false, end = false;
    while (++i < argc) {
        char *a = argv[i];
        if (!end && eq(a, "--json")) {
            json = true;
            continue;
        }
        if (!end && !strncmp(a, "--json=", 7))
            return 129;
        fetch_args[out++] = a;
        if (*a == '-' && !end) {
            if (eq(a, "--no-write-fetch-head"))
                no_write = true;
            else if (eq(a, "--no-tags"))
                no_tags = true;
            else if (!eq(a, "-q") && !eq(a, "--quiet"))
                unsupported = true;
            if (eq(a, "--"))
                end = true;
        } else if (count++ == 0)
            remote = a;
        else
            ref = a;
    }
    fetch_args[out] = NULL;
    if (getenv("GIT_CONFIG") || unsupported || count != 2 || strpbrk(remote, "/:@ \t\n"))
        return delegate();
    query.short_name = strncmp(ref, "refs/heads/", 11) != 0;
    if (!query.short_name)
        ref += 11;
    else if (!strncmp(ref, "refs/", 5) || eq(ref, "HEAD") || eq(ref, "@") || eq(ref, "tag") ||
             ((strlen(ref) == 40 || strlen(ref) == 64) &&
              !ref[strspn(ref, "0123456789abcdefABCDEF")]))
        return delegate();
    if (*ref == '+' || strlen(ref) >= sizeof(query.branch) || strstr(ref, "./") ||
        !cleft_refs_is_valid_branch_name(ref) || !cleft_refs_is_valid_branch_name(remote) ||
        getenv("GIT_DIR") || getenv("GIT_COMMON_DIR") || getenv("GIT_WORK_TREE") ||
        getenv("GIT_OBJECT_DIRECTORY") || cleft_repo_discover(NULL, &repo))
        return delegate();
    strcpy(query.branch, ref);
    tracking = str("refs/remotes/%s/%s", remote, ref);
    if (cleft_refs_is_symref(repo.common_dir, tracking))
        return delegate();
    head = str("%s/FETCH_HEAD", repo.git_dir);
    signal(SIGPIPE, SIG_IGN);
    return coordinate(repo.common_dir);
}

int main(int argc, char **argv) {
    int status = run(argc, argv);
    free_arena();
    return status;
}
