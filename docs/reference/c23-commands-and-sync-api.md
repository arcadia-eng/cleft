# C23 command and sync API

The command functions return process exit codes. The [core error values](c23-core-api.md#error-values) apply to lower-level calls such as repository discovery.
Run command entry points in a process that can change its working directory, install signal handlers or replace itself with Git.

## Worktree commands in worktree.h

`source_repo` stores `is_bare` and three path buffers.
`top_level` names the checkout root and stays empty for a bare repository.
`git_dir` names the private Git directory. `common_dir` names the shared directory that holds objects and registrations.

- `int source_read_dotgit_gitdir(const char *dir, char *out, size_t out_sz)` Read the `gitdir:` pointer in a checkout's `.git` file. Return 1 for a usable path, 0 for no pointer and -1 if the join fails.
- `int source_repo_discover(const char *start_dir, source_repo *repo)` Search parents of the supplied directory or the current directory for null or empty input. Resolve `commondir` and return `SOURCE_OK` or a negative error.
- `int source_cmd_prune(char **argv, bool dry, bool verbose, const char *expire)` Run Git's prune, then inspect stale initialization locks. Supply mutable, null-terminated arguments with the program name first. The function replaces that slot with `worktree`.
- `int source_cmd_add(const source_add_opts *opts)` Plan and register a linked checkout, populate it and write the index. The function can hand the command to Git unless the caller requires copy-on-write.
- `int source_cmd_include(const char *dest_wt_path, bool json_output)` Apply rules from `.sourceinclude` or `.worktreeinclude` to an existing path. Report the entries that succeeded. A zero count can still return 0.
- `int source_cmd_doctor(bool json_output)` Probe the worktree root or current directory. Return 0 even when the probe reports no clone support.
- `int source_refuse_require_cow(bool json_out, const char *reason)` Report a refused handoff as text or JSON with the supplied reason. Return 128.
Discovery honors `GIT_CEILING_DIRECTORIES` and `GIT_DISCOVERY_ACROSS_FILESYSTEM`.
For prune, pass the parsed `dry`, `verbose` and `expire` values alongside the original arguments.
The CLI supplies `1.hour.ago` for the extra lock check when the user gives no expiry.

For add, keep the strings in [source_add_opts](c23-core-api.md#checkout-options-and-counters) alive through the call.
Source locks `$GIT_COMMON_DIR/source-worktree.lock` during native registration. Git handles registration for relative links.
Source writes reflog entries as `source <source@localhost>`.
Source releases the registration lock before [file cloning](c23-git-and-cow-api.md#file-cloning-in-cowh).
Paths with checkout attributes can require a second index write after Git processes them.
Source applies ignored additions before calling `post-checkout`. The hook can fail after checkout creation.
See [add results](cli-worktrees.md#add-results) for counters and timing fields.

## File sharing in dedupe.h

`source_dedupe_opts` has three flags. `apply` permits changes. `json_output` selects JSON. `quiet` suppresses the text summary.
A zeroed options structure requests a scan without changes.

- `int source_dedupe_run(const char *start_dir, const source_dedupe_opts *opts, source_dedupe_report *report_out, char *err_out, size_t err_sz)` Scan the repository at `start_dir` into caller storage. Return 0 or 128. Supply an error buffer and its capacity to receive a failure description.
- `int source_cmd_dedupe(const source_dedupe_opts *opts)` Run the scan for the current directory and emit the selected report or error. Return the scan status.
`source_dedupe_report` holds the following fields:

| Members | Meaning |
| --- | --- |
| `worktrees_scanned`, `files_scanned` | Scope of the scan. |
| `candidate_files`, `deduped_files` | Files that qualify and files that changed. |
| `skipped_already_shared`, `skipped_dirty`, `skipped_other` | Counts of files that Source skipped. |
| `reclaimable_bytes`, `reclaimed_bytes` | Potential and applied logical bytes, not a free-space measurement. |
| `filesystem`, `cow_supported`, `elapsed_ms` | Filesystem name, copy-on-write support and elapsed milliseconds. |

## Cleanup and snapshots in gc.h

Set `source_gc_opts.dry_run` to preview rather than remove worktrees.
`attic` permits snapshots of eligible dirty or unmerged worktrees. `json_output` selects the report format.
Set `older_than_seconds` to 86400 to match the CLI. A zeroed structure enables removal without an age limit.

`source_attic_opts.action` takes a `source_attic_action`.
`SOURCE_ATTIC_LIST` is 0, `SOURCE_ATTIC_RESTORE` is 1 and `SOURCE_ATTIC_DROP` is 2.
Restore and drop require `id`. Only restore uses `dest_path`. A null or empty destination selects the original path.
`json_output` selects a JSON result for each action.

- `int source_parse_duration(const char *s, uint64_t *secs_out)` Convert `0` or an unsigned integer with `s`, `m`, `h`, `d` or `w` to seconds. Return `SOURCE_ERR_FORMAT` on bad input or overflow.
- `bool source_attic_id_is_valid(const char *id)` Accept 1 to 199 bytes. Reject a leading dot, consecutive dots, slashes, backslashes, ASCII controls, spaces and DEL.
- `int source_cmd_gc(const source_gc_opts *opts)` Classify linked checkouts and perform the selected actions. Inspect each decision even after a zero exit status.
- `int source_cmd_attic(const source_attic_opts *opts)` List snapshot metadata, restore a verified snapshot or delete its directory. Restore keeps the snapshot. Invalid IDs and failed operations return 128.
See [cleanup results](cli-sync-and-storage.md#cleanup-results) for per-worktree actions and [attic](cli-sync-and-storage.md#attic) for snapshot fields.

## Branch changes in sync.h

- `int source_cmd_switch(int argc, char **argv)` Pass the argument slice starting at `switch`. The parser removes `--json` in place. Leave a writable slot before `argv` for Git and a null terminator after the arguments.
`native_switch` checks repository settings with `eligible` and locks the index and `HEAD`.
`switch_locked` resolves both trees, checks for branch use and verifies the index checksum.
`checkout` calls `prepare` to check changed paths and build the next index.
`stage_file` tries a donor clone or reads a blob. `matches` checks the resulting contents.
`install` checks the original file again before changing its directory entry.

Before installation, `SOURCE_ERR_FALLBACK` lets the caller restore the working directory and execute `git switch`.
After installation starts, an error can leave changes on disk. Source reports failure rather than retrying through Git.
The [switch command](cli-sync-and-storage.md#switch) returns 128 for a branch in another worktree and 1 for native installation errors.

## Dispatch and events in sync.h

`src/main.c` starts `src-sync` for fetch, switch, status and diff.
The helper's `main` in `src/status.c` applies repeated `-C` options and handles status and diff.

- `int source_fetch_main(int argc, char **argv)` Dispatch fetch or switch with a writable argument array that starts one slot before the command.
- `bool source_private_dir(const char *dir, uid_t owner)` Create the directory with mode 0700. Reject symlinks, other owners and any group or other access.
- `bool source_peer_ok(int fd)` Set close-on-exec and verify that the peer has the caller's effective user ID.
- `int source_service_connect(const char *dir, const char *name, source_service *serve)` Connect to a verified socket or start the service under the directory lock. Return the connected descriptor or -1.
- `bool source_diff_patch(source_buf *out, const char *common_dir, source_hash_alg alg, const source_index_entry *const *entries, size_t count)` Append a unified patch for sorted index entries. On false, discard the whole buffer and use Git.
- `int monitor_start(const char *root, const char *runtime)` Start the platform monitor. Return 0 on success or -1 on failure. Keep the root string alive until shutdown.
- `int monitor_flush(void)` Deliver pending events or report a lost or unreliable stream with -1. Zero means the flush completed.
- `void monitor_stop(void)` Stop the monitor and release platform resources.
- `void status_event(const char *path, int directory)` Queue a relative path under the event mutex. Pass a nonzero directory flag to request a rebuild or a null path to signal lost events.

## Fetch broker in sync.c

These functions have file scope. The broker supplies a remote ID. The caller checks whether local objects and refs match it.

### Request identity

`run` strips `--json`, records Git arguments and accepts one remote and branch for coordination.
`Query.branch` holds up to 1023 bytes and a NUL. `Query.short_name` requests an ambiguity check against tags and other refs.

`auth_context` hashes the Git configuration and selected environment settings.
`configure` checks fetch mappings, object format, ref storage and recursion settings. `transport` checks the URL and SSH policy.
`digest` computes the SHA-256 keys. The broker key covers the common directory, remote, URL, format and authentication context.
The request key also covers the branch, short-name flag, tag policy and `FETCH_HEAD` write policy.

### Request coordination

`coordinate` opens a per-request lock under `$GIT_COMMON_DIR/source/fetch`.
`previous` reads a binary `Result` with `generation`, monotonic `started` and `finished` times in nanoseconds, `status`, `outcome`, `oid` and reserved bytes.
A waiting caller accepts a newer generation only when it finished at or after the caller's start.
The owner calls `update` and publishes the result by atomic rename.

| Internal outcome | Caller action |
| --- | --- |
| `ERROR` | Report a failed lookup. |
| `UNCHANGED` | Check the advertised tip against the tracking ref and local commit. |
| `FETCHED` | Read the commit after a Git transfer. |
| `DELEGATE` | Call `delegate` to run the original Git fetch without Source's JSON option. |

`present` implements `tracking_mode`. `CHECK_TRACKING` requires an equal tracking ID.
`READ_TRACKING` takes the ID from the tracking ref. `IGNORE_TRACKING` checks the supplied ID directly.
All three require a local commit. `fetched_oid` reads `FETCH_HEAD` or the tracking ref when writes are off.
`finish` checks shared results, updates the caller's `FETCH_HEAD` when needed and emits the [fetch result](cli-sync-and-storage.md#fetch).

### Transport

`broker` connects to a Unix socket or starts `serve` in `%s/source-%u`. The placeholders name the base directory and numeric user ID.
Source checks `XDG_RUNTIME_DIR` first, then `TMPDIR` if the first variable is empty or unset.
It uses `/tmp` if the base path is missing, relative or too long.
The server reads a `Query` and returns a 66-byte reply with an outcome byte and space for the hexadecimal ID.

`connect_helper` starts SSH or Git's HTTP helper and checks protocol v2, `ls-refs` and object format.
`lookup` sends ref prefixes and rejects ambiguous replies. `valid_oid` checks width, lowercase hexadecimal digits and a nonzero value.
`packet` and `read_packet` handle Git packet lines. `helper_line` reads the HTTP helper handshake.
`receive` polls for input and `send_text` writes a full string.
`disconnect_helper` closes the stream and reaps the child. An open HTTP stream can stay idle for 120 seconds.
SSH uses a separate connection control path with a 120-second persistence setting.

## Status monitor in status.c

`query` requires the checkout root. It uses `/tmp/source-status-%u`, where `%u` is the effective user ID.
The root, device, inode and selected environment settings determine the socket name.
`launch` starts `serve_status` with only the listener and standard streams open.
The client sends one mode byte. The server replies with a native `size_t` length and the payload. Status and path records end in NUL. Mode `u` returns an empty reply, a patch ending in a newline or the same NUL-delimited paths for Git.
The client accepts replies smaller than 64 MiB. The server exits after five idle minutes or an unreliable snapshot.

1. `snapshot` loads the index and seeds paths with `git --no-optional-locks status --porcelain=v1 -z -uall`.
2. `metadata` and `remember` store file identities and timestamps. `current` checks them before reuse.
3. `status_event` ignores paths under `.git/`. Directory, ignore and attribute events request a new snapshot. Ordinary file events enter the pending buffer.
4. `reconcile` rechecks hard links, flushes events and calls `refresh` for changed paths. `mark` updates the two status characters and the list of unstaged changes.
5. `render` emits status records, a patch or changed paths. `show_status` formats text or JSON. `run_diff` passes literal paths to Git.

A failed query lets the client ask Git directly. See [status](cli-sync-and-storage.md#status) and [diff](cli-sync-and-storage.md#diff) for supported options.

### Platform callbacks

On Linux, `watch_dir` in `monitor_linux.c` installs recursive inotify watches below the current directory and skips `.git`.
The flush loop drains the queue and adds watches for new directories. Overflow or a lost watch invalidates the reply.

On macOS, `receive_events` in `monitor_darwin.c` converts FSEvents paths to relative names.
A flush creates a temporary marker in the runtime directory and waits up to 500 milliseconds for its event batch.
On timeout, `monitor_flush` clears the marker on the `source.status` serial queue before it drains any late signal.
