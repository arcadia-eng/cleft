#ifndef CLEFT_DEDUPE_H
#define CLEFT_DEDUPE_H

#include "cleft.h"

typedef struct {
    bool apply;
    bool json_output;
    bool quiet;
} cleft_dedupe_opts;

typedef struct {
    uint64_t worktrees_scanned;
    uint64_t files_scanned;
    uint64_t candidate_files;
    uint64_t deduped_files;
    uint64_t skipped_already_shared;
    uint64_t skipped_dirty;
    uint64_t skipped_other;
    uint64_t reclaimable_bytes;
    uint64_t reclaimed_bytes;
    char filesystem[64];
    bool cow_supported;
    double elapsed_ms;
} cleft_dedupe_report;

int cleft_dedupe_run(
    const char *start_dir,
    const cleft_dedupe_opts *opts,
    cleft_dedupe_report *report_out,
    char *err_out,
    size_t err_sz
);
void cleft_dedupe_emit_error(bool json_output, const char *err_msg);
int cleft_cmd_dedupe(const cleft_dedupe_opts *opts);

#endif
