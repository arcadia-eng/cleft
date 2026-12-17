#define _DARWIN_C_SOURCE
#include "status.h"
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <pthread.h>

static dispatch_semaphore_t observed;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static char runtime_dir[PATH_MAX], marker[PATH_MAX];

static FSEventStreamRef stream;
static dispatch_queue_t queue;

static void receive_events(ConstFSEventStreamRef source, void *context, size_t count, void *paths,
                           const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]) {
    (void)source;
    (void)ids;
    const char *root = context;
    size_t len = strlen(root);
    for (size_t i = 0; i < count; i++) {
        const char *p = ((char **)paths)[i];
        if ((flags[i] & (kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagRootChanged |
                         kFSEventStreamEventFlagMount | kFSEventStreamEventFlagUnmount |
                         kFSEventStreamEventFlagEventIdsWrapped))) {
            status_event(NULL, 0);
            continue;
        }
        if (!strncmp(p, runtime_dir, strlen(runtime_dir))) {
            pthread_mutex_lock(&mutex);
            if (!strcmp(p, marker)) {
                marker[0] = 0;
                dispatch_semaphore_signal(observed);
            }
            pthread_mutex_unlock(&mutex);
            continue;
        }
        if (strncmp(p, root, len) || p[len] != '/') {
            status_event(NULL, 0);
            continue;
        }
        status_event(p + len + 1, (flags[i] & kFSEventStreamEventFlagItemIsDir) != 0);
    }
}

int monitor_start(const char *root, const char *runtime) {
    CFStringRef path = CFStringCreateWithFileSystemRepresentation(NULL, root);
    if (!path)
        return -1;
    if (!realpath(runtime, runtime_dir)) {
        CFRelease(path);
        return -1;
    }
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
    stream = FSEventStreamCreate(NULL, receive_events, &context, paths, kFSEventStreamEventIdSinceNow, 0.001,
                                 kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer |
                                     kFSEventStreamCreateFlagWatchRoot);
    CFRelease(paths);
    if (!stream)
        return -1;
    queue = dispatch_queue_create("cleft.status", DISPATCH_QUEUE_SERIAL);
    FSEventStreamSetDispatchQueue(stream, queue);
    if (FSEventStreamStart(stream)) {
        observed = dispatch_semaphore_create(0);
        return 0;
    }
    FSEventStreamInvalidate(stream);
    FSEventStreamRelease(stream);
    stream = NULL;
    dispatch_release(queue);
    return -1;
}

static void barrier(void *context) { (void)context; }

int monitor_flush(void) {
    pthread_mutex_lock(&mutex);
    int n = snprintf(marker, sizeof(marker), "%s/barrier.XXXXXX", runtime_dir);
    int fd = n > 0 && (size_t)n < sizeof(marker) ? mkstemp(marker) : -1;
    if (fd >= 0) {
        close(fd);
        unlink(marker);
    }
    pthread_mutex_unlock(&mutex);
    if (fd < 0)
        return -1;
    FSEventStreamFlushSync(stream);
    if (dispatch_semaphore_wait(observed, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC)))
        return -1;
    dispatch_sync_f(queue, NULL, barrier);
    return 0;
}

void monitor_stop(void) {
    if (!stream)
        return;
    FSEventStreamStop(stream);
    FSEventStreamInvalidate(stream);
    dispatch_sync_f(queue, NULL, barrier);
    FSEventStreamRelease(stream);
    dispatch_release(queue);
    dispatch_release(observed);
    stream = NULL;
}
