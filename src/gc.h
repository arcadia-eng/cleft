#ifndef SOURCE_GC_H
#define SOURCE_GC_H

#include "source.h"

typedef struct {
    bool dry_run;
    bool attic;
    bool json_output;
    uint64_t older_than_seconds;
} source_gc_opts;

typedef enum {
    SOURCE_ATTIC_LIST = 0,
    SOURCE_ATTIC_RESTORE = 1,
    SOURCE_ATTIC_DROP = 2
} source_attic_action;

typedef struct {
    source_attic_action action;
    bool json_output;
    const char *id;
    const char *dest_path;
} source_attic_opts;

int source_parse_duration(const char *s, uint64_t *secs_out);
bool source_attic_id_is_valid(const char *id);
int source_cmd_gc(const source_gc_opts *opts);
int source_cmd_attic(const source_attic_opts *opts);

#endif
