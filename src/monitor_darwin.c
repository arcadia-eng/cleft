#define _DARWIN_C_SOURCE
#include "sync.h"
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static FSEventStreamRef stream;
static dispatch_queue_t queue;
static dispatch_semaphore_t observed;
static char runtime_dir[PATH_MAX];
static const char *marker;

static void set_marker(void *path) { marker = path; }

static void receive_events(ConstFSEventStreamRef source, void *context, size_t count, void *paths,
                           const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]) {
    (void)source;
    (void)ids;
    const char *root = context;
    size_t len = strlen(root), runtime_len = strlen(runtime_dir);
    bool matched = false;
    for (size_t i = 0; i < count; i++) {
        const char *p = ((char **)paths)[i];
        if ((flags[i] & (kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagRootChanged |
                         kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagUserDropped |
                         kFSEventStreamEventFlagMount | kFSEventStreamEventFlagUnmount |
                         kFSEventStreamEventFlagEventIdsWrapped))) {
            status_event(NULL, 0);
            continue;
        }
        if (!strncmp(p, runtime_dir, runtime_len) && (!p[runtime_len] || p[runtime_len] == '/')) {
            if (marker && !strcmp(p, marker)) {
                marker = NULL;
                matched = true;
            }
            continue;
        }
        if (strncmp(p, root, len) || p[len] != '/') {
            status_event(NULL, 0);
            continue;
        }
        status_event(p + len + 1, (flags[i] & kFSEventStreamEventFlagItemIsDir) != 0);
    }
    if (matched)
        dispatch_semaphore_signal(observed);
}

static int start_stream(const char *root) {
    CFStringRef path = CFStringCreateWithFileSystemRepresentation(NULL, root);
    if (!path)
        return -1;
    CFStringRef dir = CFStringCreateWithFileSystemRepresentation(NULL, runtime_dir);
    if (!dir) {
        CFRelease(path);
        return -1;
    }
    const void *values[] = {path, dir};
    CFArrayRef paths = CFArrayCreate(NULL, values, 2, &kCFTypeArrayCallBacks);
    CFRelease(dir);
    CFRelease(path);
    if (!paths)
        return -1;
    FSEventStreamContext context = {.info = (void *)root};
    stream = FSEventStreamCreate(NULL, receive_events, &context, paths, kFSEventStreamEventIdSinceNow, 0.0,
                                 kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer |
                                     kFSEventStreamCreateFlagWatchRoot);
    CFRelease(paths);
    if (!stream)
        return -1;
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
        DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    queue = dispatch_queue_create("source.status", attr);
    observed = dispatch_semaphore_create(0);
    FSEventStreamSetDispatchQueue(stream, queue);
    if (FSEventStreamStart(stream))
        return 0;
    FSEventStreamInvalidate(stream);
    FSEventStreamRelease(stream);
    stream = NULL;
    dispatch_release(queue);
    dispatch_release(observed);
    return -1;
}

int monitor_start(const char *root, const char *runtime) {
    if (!realpath(runtime, runtime_dir) ||
        strlcat(runtime_dir, "/m-XXXXXX", sizeof(runtime_dir)) >= sizeof(runtime_dir) ||
        !mkdtemp(runtime_dir))
        return -1;
    if (!start_stream(root))
        return 0;
    rmdir(runtime_dir);
    return -1;
}

static bool touch_marker(const char *path) {
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    int rc = close(fd);
    return !unlink(path) && !rc;
}

int monitor_flush(void) {
    static unsigned long long sequence;
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/barrier.%llu", runtime_dir, ++sequence);
    if (n < 0 || (size_t)n >= sizeof(path))
        return -1;
    dispatch_sync_f(queue, path, set_marker);
    if (touch_marker(path)) {
        FSEventStreamFlushSync(stream);
        dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC);
        if (!dispatch_semaphore_wait(observed, deadline))
            return 0;
    }
    dispatch_sync_f(queue, NULL, set_marker);
    dispatch_semaphore_wait(observed, DISPATCH_TIME_NOW);
    return -1;
}

void monitor_stop(void) {
    if (!stream)
        return;
    FSEventStreamStop(stream);
    FSEventStreamInvalidate(stream);
    dispatch_sync_f(queue, NULL, set_marker);
    FSEventStreamRelease(stream);
    dispatch_release(queue);
    dispatch_release(observed);
    stream = NULL;
    rmdir(runtime_dir);
}
