#ifndef SOURCE_DEDUPE_H
#define SOURCE_DEDUPE_H

#include "source.h"

typedef struct {
    bool apply;
    bool json_output;
    bool quiet;
} source_dedupe_opts;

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
} source_dedupe_report;

int source_dedupe_run(
    const char *start_dir,
    const source_dedupe_opts *opts,
    source_dedupe_report *report_out,
    char *err_out,
    size_t err_sz
);
void source_dedupe_emit_error(bool json_output, const char *err_msg);
int source_cmd_dedupe(const source_dedupe_opts *opts);

#endif
