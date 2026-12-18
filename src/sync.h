#ifndef SOURCE_SYNC_H
#define SOURCE_SYNC_H

#include "source.h"

typedef void source_service(int listener, const char *dir, const char *path);

bool source_private_dir(const char *dir, uid_t owner);
int source_service_connect(const char *dir, const char *name, source_service *serve);
bool source_peer_ok(int fd);
int source_cmd_switch(int argc, char **argv);
int source_fetch_main(int argc, char **argv);
int monitor_start(const char *root, const char *runtime);
int monitor_flush(void);
void monitor_stop(void);
void status_event(const char *path, int directory);

#endif
