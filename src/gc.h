#ifndef CLEFT_GC_H
#define CLEFT_GC_H

#include "cleft.h"

typedef struct {
    bool dry_run;
    bool attic;
    bool json_output;
    uint64_t older_than_seconds;
} cleft_gc_opts;

typedef enum {
    CLEFT_ATTIC_LIST = 0,
    CLEFT_ATTIC_RESTORE = 1,
    CLEFT_ATTIC_DROP = 2
} cleft_attic_action;

typedef struct {
    cleft_attic_action action;
    bool json_output;
    const char *id;
    const char *dest_path;
} cleft_attic_opts;

int cleft_parse_duration(const char *s, uint64_t *secs_out);
bool cleft_attic_id_is_valid(const char *id);
int cleft_cmd_gc(const cleft_gc_opts *opts);
int cleft_cmd_attic(const cleft_attic_opts *opts);

#endif
