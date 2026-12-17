#ifndef CLEFT_STATUS_H
#define CLEFT_STATUS_H

int cleft_fetch_main(int argc, char **argv);
int monitor_start(const char *root, const char *runtime);
int monitor_flush(void);
void monitor_stop(void);
void status_event(const char *path, int directory);

#endif
