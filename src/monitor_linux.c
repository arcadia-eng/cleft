#define _GNU_SOURCE
#include "status.h"
#include "util.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

static int stream = -1;
static char **dirs;
static size_t capacity;

static int watch_dir(const char *path) {
    int wd =
        inotify_add_watch(stream, path,
                          IN_ONLYDIR | IN_DONT_FOLLOW | IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                              IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF);
    if (wd < 0)
        return -1;
    if ((size_t)wd >= capacity) {
        size_t n = (size_t)wd * 2 + 16;
        char **next = reallocarray(dirs, n, sizeof(*dirs));
        if (!next)
            return -1;
        memset(next + capacity, 0, (n - capacity) * sizeof(*dirs));
        dirs = next;
        capacity = n;
    }
    if (dirs[wd] || !(dirs[wd] = strdup(path)))
        return -1;
    DIR *d = opendir(path);
    if (!d)
        return -1;
    int rc = -1;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            rc = errno ? -1 : 0;
            break;
        }
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strcmp(e->d_name, ".git"))
            continue;
        if (e->d_type != DT_DIR && e->d_type != DT_UNKNOWN)
            continue;
        char child[SOURCE_PATH_MAX];
        struct stat st;
        if (source_path_join(child, sizeof(child), path, e->d_name) || lstat(child, &st) ||
            (S_ISDIR(st.st_mode) && watch_dir(child)))
            break;
    }
    closedir(d);
    return rc;
}

int monitor_start(const char *root, const char *runtime) {
    (void)root;
    (void)runtime;
    stream = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    return stream < 0 ? -1 : watch_dir(".");
}

int monitor_flush(void) {
    _Alignas(struct inotify_event) char buf[65536];
    for (;;) {
        ssize_t n = read(stream, buf, sizeof(buf));
        if (n <= 0)
            return n < 0 && errno == EAGAIN ? 0 : -1;
        for (size_t i = 0; i < (size_t)n;) {
            const struct inotify_event *e = (const void *)(buf + i);
            i += sizeof(*e) + e->len;
            if ((e->mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_UNMOUNT | IN_DELETE_SELF | IN_MOVE_SELF)) ||
                !e->len || e->wd < 0 || (size_t)e->wd >= capacity || !dirs[e->wd])
                return -1;
            char path[SOURCE_PATH_MAX];
            if (source_path_join(path, sizeof(path), dirs[e->wd], e->name))
                return -1;
            if (e->mask & IN_ISDIR) {
                if (!(e->mask & (IN_CREATE | IN_MOVED_TO)) || watch_dir(path))
                    return -1;
            }
            status_event(path + 2, (e->mask & IN_ISDIR) != 0);
        }
    }
}

void monitor_stop(void) {
    if (stream >= 0)
        close(stream);
    stream = -1;
    for (size_t i = 0; i < capacity; i++)
        free(dirs[i]);
    free(dirs);
    dirs = NULL;
    capacity = 0;
}
