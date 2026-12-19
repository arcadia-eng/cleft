# Sync and storage commands

Use `src fetch` to update a branch tip, `src status` and `src diff` to inspect edits, and `src switch` to change branches.
For checkout creation and registration, see [worktree commands](cli-worktrees.md).

## Global options

The standalone Arcadia Source command is `src` because `source` is a built-in command in Bash and Zsh.
You can also run `arcadia source` with the same arguments.
The build produces `bin/src` and `bin/src-sync`. The `make install` target also installs `git-src` for `git src`.

```text
src [-C directory] command [arguments]
arcadia source [-C directory] command [arguments]
git src [-C directory] command [arguments]
src -h | --help | help
src -V | --version | version
```

Repeat `-C directory` or `-Cdirectory` before the command to change directories in order.
Each relative directory starts at the preceding one. An empty directory argument leaves the current directory unchanged.
`-h`, `--help` and `help` print usage. `-V`, `--version` and `version` print `src` and the version.

Keep Git on `PATH`. For fetch, status, diff and switch, `src` looks for `src-sync` beside its executable.
It then tries `../libexec/source/src-sync`.
Put `--json` after a command that accepts it. It is not a global option.

## Fetch

```text
src fetch [-q | --quiet] [--no-tags] [--no-write-fetch-head] [--json] remote branch
```

Name one configured remote and one short branch or full `refs/heads/` name.
For example, `src fetch --json origin main` asks the server for the current tip.
If the tracking ref matches and the local object database contains the commit, Source skips the transfer.
Otherwise Git fetches the branch. Source coordinates overlapping requests in `$GIT_COMMON_DIR/source/fetch`. Matching requests can share one result. A later request checks the server again.

| Option | Effect |
| --- | --- |
| `-q`, `--quiet` | Ask Git to suppress progress. JSON output still appears. |
| `--no-tags` | Disable Git's automatic tag following. |
| `--no-write-fetch-head` | Leave this checkout's `FETCH_HEAD` alone. Otherwise each caller updates its own file. |
| `--json` | Print a result object. `--json=value` is invalid. |

Source checks protocol v2 over HTTP, HTTPS or supported SSH URLs.
It expects file refs and the usual `refs/heads/*:refs/remotes/REMOTE/*` mapping, with an optional leading `+`.
Custom SSH commands, URL rewrites, recursive submodule fetches and ambiguous names can select Git instead.
Other argument lists, including `--all`, `--prune`, `--` and omitted operands, go to Git.

Check `outcome` before reading the other JSON fields:

| Outcome | Other fields |
| --- | --- |
| `unchanged`, `fetched` | `shared` says whether this caller reused a result. `exit_status` is zero. `elapsed_ns` counts nanoseconds. `oid` gives the commit ID. |
| `error` | The same fields give a nonzero `exit_status` and an empty `oid`. A failed coordinated request tries to clear `FETCH_HEAD` unless writes are off. |
| `delegated` | `exit_code` gives Git's status. Source captures Git's stdout and leaves stderr visible. |

## Status

```text
src status [-s | --short | --porcelain | --porcelain=v1] [-uno | -unormal | -uall | -u] [--json]
```

The default is short output. Read each line as two status characters, a space and a path.
The first character describes the index. The second describes the worktree. `??` marks an untracked path.
The monitor uses `status.showUntrackedFiles`, normally `normal`, unless you override it:

| Option | Untracked paths |
| --- | --- |
| `-uno` | Omit them. |
| `-unormal` | Collapse untracked directories. |
| `-u`, `-uall` | Show individual files. |

`--json` prints an array. Each object has a two-character `status` and a `path`.
Renames and copies also contain `from` for the old path. A clean checkout yields `[]`.
Source can convert Git's NUL-delimited porcelain output when it cannot use the monitor.
Other options and pathspecs go to Git without `--json`. With `--json` they return 129.

Run at the worktree root to use the monitor. It starts with Git's status, then checks filesystem events before each reply.
Sparse checkouts, unresolved merges, filters and lost events can require Git.
With no arguments the fallback runs `git status --short`. With arguments it keeps Git's options as supplied.

## Diff

```text
src diff [--stat | --name-only]
```

Show unstaged changes to tracked paths. The default prints a patch.
`--stat` shows a change summary. `--name-only` lists paths.
The monitor can write small text patches to a pipe or file. Otherwise Source can pass changed paths to Git as literal pathspecs. An empty result exits 0 without output.
Multiple options, revisions, explicit paths and options such as `--cached` go to Git.
There is no Source JSON mode for diff.

## Switch

```text
src switch [-q | --quiet] [--json] branch
```

Name one existing local branch. Source checks whether another worktree holds it and verifies the index checksum.
It compares the two commit trees and checks affected paths against the index and disk.
It tries to clone matching files, reads other blobs and checks the result before installing each replacement.
It then publishes the index and updates `HEAD`.

`-q` or `--quiet` suppresses the branch message on stderr. Native success with `--json` prints an object with `branch`.
Source strips `--json` before handing work to Git. A successful handoff can therefore produce no JSON.
Options such as `-c`, `--detach` and `--discard-changes` select Git.
Hooks, attribute rules, local edits on affected paths or a Git operation in progress can also select Git.

If installation fails, Source returns 1 rather than starting a second checkout.
Some paths may already have changed. Inspect `git status` and `git diff` before trying again.

## Dedupe

```text
src dedupe [--apply] [--json] [-q | --quiet] [-h | --help]
```

The default only reports candidates. Use `--apply` to share extents between clean, identical tracked files on the same filesystem.
Source groups files by device, size and blob ID, then checks the bytes.
It skips dirty files, symlinks, hard links, empty files and extents that already share storage.
Linux uses `FIDEDUPERANGE`. On APFS, Source clones and renames files, then refreshes index metadata.
Stop editors and other writers before applying changes on APFS.

`-q` or `--quiet` suppresses the text report. `--json` still prints an object:

| Fields | Meaning |
| --- | --- |
| `ok`, `dry_run` | Success and whether Source only scanned. |
| `worktrees_scanned`, `files_scanned` | Worktrees and files examined. |
| `candidate_files`, `deduped_files` | Files eligible for sharing and files that Source changed. |
| `skipped_already_shared`, `skipped_dirty`, `skipped_other` | Counts by reason for skipping a file. |
| `reclaimable_bytes`, `reclaimed_bytes` | Potential and applied logical bytes. Compression or other references can reduce actual disk savings. |
| `filesystem`, `cow_supported`, `elapsed_ms` | Filesystem name, clone support and runtime in milliseconds. |

## GC

```text
src gc [-n | --dry-run] [--older-than duration] [--attic] [--json] [-h | --help]
```

**Without `--dry-run`, this command removes worktrees.** It never removes the main worktree.
Save ignored files elsewhere first. The attic does not store them.

1. Preview with `src gc -n --attic --json`.
2. Check `action` and `reason` for each linked checkout.
3. Omit `-n` only when you want to apply the plan. Source scans again.

`-n` or `--dry-run` skips snapshot writes and removals.
`--older-than duration` or `--older-than=duration` sets the minimum age. The default is `24h`.
Use `0` to disable the age check or a whole number with `s`, `m`, `h`, `d` or `w` for seconds, minutes, hours, days or weeks.
Source uses the latest modification time of the root and entries outside `.git`.

Source removes clean worktrees whose commits have merged into `main_ref`.
It tries the symbolic target of `origin/HEAD`, local `main`, local `master`, `origin/main` and `origin/master` in order.
As a last choice, it resolves `HEAD` in the current checkout and checks the main checkout's symbolic name.
It keeps dirty or unmerged worktrees unless you supply `--attic`.
That option saves eligible worktrees under `$GIT_COMMON_DIR/source-attic/` before forced removal.
Source verifies the SHA-256 manifest and any Git bundle before publishing a snapshot.

Source skips the current worktree, missing paths, Git locks and live process or session locks.
It checks `index.lock`, `HEAD.lock`, `.git.lock`, `source.pid`, `.source.lock`, `.act.lock`, `.act/lock`, `.act/pid` and `.agent.lock`.
A dead PID alone does not block cleanup.
Conflicts, incomplete scans, nested checkouts and operations in progress can prevent archiving.

### Cleanup results

`--json` prints these fields:

| Fields | Meaning |
| --- | --- |
| `ok`, `dry_run`, `attic` | Scan success, preview mode and whether the caller requested snapshots. |
| `older_than_seconds`, `main_ref` | Age threshold in seconds and merge target. |
| `scanned`, `removed`, `attic_removed` | Linked registrations examined, ordinary removals and removals after a snapshot. |
| `skipped_locked`, `skipped_active`, `kept_dirty` | Locked, active and retained worktrees. The last count can include failed removals. |
| `reclaimed_bytes`, `elapsed_ms` | Logical sizes of removed files and links, and runtime in milliseconds. |
| `worktrees` | Array of individual decisions. |

Each decision contains `path`, `admin_name`, `branch`, `head`, `locked`, `dirty_files`, `untracked_files`, `unmerged_commits`, `disk_bytes`, `last_mtime` and `attic_id`.
`last_mtime` counts seconds since the Unix epoch. An empty `attic_id` means this run recorded no snapshot for that entry.

- `status` is `locked`, `active`, `prunable`, `unmerged`, `dirty_unmerged`, `clean_merged` or `dirty`.
- `action` is `skip`, `kept`, `would_remove`, `would_attic`, `removed` or `attic_removed`.
- `reason` explains a skip or retention. Check for `attic_failed` and `remove_failed` even when the command exits 0.

Skip reasons include `git_locked`, `current_worktree`, `git_lock_file`, `live_lock`, `live_pid`, `missing_dir` and `newer_than_threshold`.
Source can also report `in_progress_op`, `unmerged_conflicts`, `dirty_submodule` or the retained worktree's status.

## Attic

```text
src attic list [--json]
src attic restore [--json] [--] id [path]
src attic drop [--json] [--] id
```

Use an ID from `list`, not a directory path. IDs start with a UTC timestamp and include the registration name. Each action accepts `-h` or `--help`.
Use `--` before an ID that starts with a hyphen.

### List snapshots

`src attic list` prints the ID, branch, abbreviated commit and original path, newest first.
`--json` returns `ok`, `attic_dir` and a `snapshots` array. Each snapshot contains:

| Fields | Meaning |
| --- | --- |
| `id`, `created_at`, `created_epoch`, `original_path` | Snapshot name, timestamp, Unix time in seconds and source path. |
| `branch`, `head`, `base`, `main_ref` | Branch, saved commit, merge base and merge target. |
| `dirty_files`, `staged_files`, `unstaged_files`, `untracked_files` | File counts at capture. |
| `unmerged_commits`, `disk_bytes` | Commit count and logical size. |
| `has_staged_patch`, `has_unstaged_patch`, `has_bundle`, `has_untracked` | Which changes the snapshot stores. |
| `manifest_sha256` | Digest for the snapshot manifest. |

### Restore a snapshot

`src attic restore id` uses the original path. Give a different path after the ID to restore elsewhere.
The destination must not exist. Source verifies the manifest and any bundle, imports commits and creates a locked checkout.
It recreates a missing branch or reuses a free branch at the saved commit. Otherwise it detaches `HEAD`.
It applies staged changes before unstaged changes, restores untracked files and links, then unlocks the checkout. The snapshot remains.

`--json` returns `ok`, `id`, `path`, `branch`, `head`, `detached`, `staged_applied`, `unstaged_applied`, `bundle_applied` and the count `untracked_restored`.

### Drop a snapshot

`src attic drop id` deletes the snapshot directory without confirmation. It does not remove a restored worktree.
`--json` returns `ok`, `id` and `dropped`.

## Exit codes

| Code | Meaning |
| --- | --- |
| `0` | Success, including help, version, previews and cleanup scans that kept worktrees. |
| `1` | Missing command, helper startup failure, fetch failure, switch installation error or some setup and output errors. |
| `127` | Source could not execute Git on a direct handoff such as switch or diff. |
| `128` | Failed directory change, fatal repository error, occupied branch, invalid storage option, bad duration or failed attic operation. |
| `129` | Missing `-C` value, `fetch --json=value` or unsupported arguments with `status --json`. |

Delegated commands normally return Git's status. Storage commands accept `-h` or `--help` for usage.
Their JSON errors normally contain `ok: false` and `error`. A missing attic action prints a text error.
