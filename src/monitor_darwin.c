#define _DARWIN_C_SOURCE
#include "status.h"
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <string.h>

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
                         kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagUserDropped |
                         kFSEventStreamEventFlagMount | kFSEventStreamEventFlagUnmount |
                         kFSEventStreamEventFlagEventIdsWrapped))) {
            status_event(NULL, 0);
            continue;
        }
        if (strncmp(p, root, len) || p[len] != '/') {
            status_event(NULL, 0);
            continue;
        }
        status_event(p + len + 1, (flags[i] & kFSEventStreamEventFlagItemIsDir) != 0);
    }
}

int monitor_start(const char *root) {
    CFStringRef path = CFStringCreateWithFileSystemRepresentation(NULL, root);
    if (!path)
        return -1;
    const void *values[] = {path};
    CFArrayRef paths = CFArrayCreate(NULL, values, 1, &kCFTypeArrayCallBacks);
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
    if (FSEventStreamStart(stream))
        return 0;
    FSEventStreamInvalidate(stream);
    FSEventStreamRelease(stream);
    stream = NULL;
    dispatch_release(queue);
    return -1;
}

static void barrier(void *context) { (void)context; }

int monitor_flush(void) {
    FSEventStreamFlushSync(stream);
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
    stream = NULL;
}
