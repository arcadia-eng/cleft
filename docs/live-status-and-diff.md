# Live status and diff

Run these commands at the worktree root. The first request starts a monitor and reads the index. Later requests reuse the same list of changed paths.

```sh
src status
src status --json -uall
src diff --name-only
src diff --stat
src diff
```

`src status` defaults to short output. The first column compares the index with `HEAD`. The second compares the working file with the index. For example, `MM` means you staged a change and then edited the file again.

## Choose the output

| Request | Result |
| --- | --- |
| `status`, `status -s` or `status --short` | Two status columns and a path |
| `status --porcelain` or `status --porcelain=v1` | Git's version 1 status format |
| `status --json` | An array of objects with `status` and `path`, plus `from` for a rename or copy |
| `diff` | Git's patch for unstaged tracked changes |
| `diff --name-only` or `diff --stat` | Git's path list or change summary |

`status.showUntrackedFiles` sets the default. `normal` groups files under an untracked directory. `all` lists each file. `no` omits untracked files. Override it with `-unormal`, `-uall` or `-uno`. A bare `-u` means `-uall`.

Use `src diff --cached` for staged changes. Source passes that request to Git. It also passes path arguments and other diff options to Git. `status --json` rejects unsupported options and path arguments with exit status 129.

## What the first call reads

`serve_status` in `src/status.c` starts the filesystem monitor before it takes a snapshot. This order lets it collect events during the initial scan.

1. Source checks the repository root and records file metadata for the index, `HEAD`, branch ref, packed refs, configuration and ignore files.
2. It reads the index and builds a table of tracked paths and parent directories. It records tracked files with more than one hard link.
3. It runs `git --no-optional-locks status --porcelain=v1 -z -uall`. Git supplies the initial status columns, including staged changes and individual untracked names.

The daemon serves one worktree and exits after 300 idle seconds. It starts again on demand. The [status socket](configuration.md#runtime-files) depends on the directory identity, so a new checkout at the same path can get a different daemon.

## How the monitor catches up

### macOS

`src/monitor_darwin.c` uses file events from FSEvents. It watches the worktree and a private runtime directory on one serial queue. To flush pending events, Source creates and unlinks a `barrier.` marker with a unique suffix.

Source flushes the stream and waits up to 500 milliseconds for the callback to process the batch that contains the marker. A missed marker, a root change or a request for a full rescan invalidates the incremental result.

### Linux

`src/monitor_linux.c` installs an inotify watch on the root and each subdirectory. It skips `.git` during the initial walk and does not follow directory symlinks.

Source drains the nonblocking descriptor until it gets `EAGAIN`. It adds watches for new directories and directories that move into the tree. Queue overflow, a lost watch or a move of a watched directory can end the session.

## How Source reconciles changes

Before each reply, Source checks its metadata records. An index replacement after `git add` can trigger a new snapshot. Source also checks the file that `core.excludesFile` names, even outside the worktree.

`reconcile` first rechecks tracked hardlinks. A write through a name outside the worktree can change the same inode without a local path event.

Source then processes up to four batches. Each pass flushes the monitor, takes the pending paths and checks the metadata again. A fifth flush must find no more work. If edits continue, Source asks Git for the answer.

| Event | Action |
| --- | --- |
| Tracked regular file | Check the executable bit if `core.fileMode` is true. If that check finds no change, compare the blob ID with the index. |
| Missing tracked file | Keep the staged column and mark the working file deleted. |
| New file | Ask `git check-ignore --no-index` whether to omit it. |
| Directory, `.gitignore` or `.gitattributes` change | Rebuild the snapshot or use Git if the monitor cannot follow the change. |

## Where the work scales with changes

For a stable snapshot, status walks the dirty paths. Diff walks a separate list of tracked paths with unstaged changes. If the list is empty, Source skips `git diff`.

When you pipe or redirect plain `src diff`, the monitor can format small text changes without starting Git. It compares each working file with its indexed blob. It handles up to 16 files, 256 KiB and 4,096 lines per side, and 64 inserted or deleted lines per file.

For terminal output, custom formatting, ambiguous edits or unsupported files, the client runs `git --no-optional-locks --literal-pathspecs diff` with `--` before the changed names. The monitor stays available.

This is the O(changed) part of each request. The initial scan and rebuilds still visit the index. Source also reads changed file contents, rechecks hardlinks and sorts the dirty list when its membership or status changes. Git's patch cost depends on the files.

## When Git answers instead

- The snapshot rejects split, sparse or unmerged indexes, gitlinks, extended entry flags and assume-unchanged entries. Rename and copy records also require Git.
- Source checks `.gitattributes` at the root and in tracked parent directories. It also checks `info/attributes` and the user attributes file. Rules containing `working-tree-encoding`, `filter=` or `eol=` disable the snapshot.
- A configured `core.attributesFile`, content filters, automatic line conversion or an active `core.fsmonitor` also send the request to Git.
- If you set `GIT_GLOB_PATHSPECS`, Source sends diff to Git without adding literal path arguments.
- If the monitor loses events or the client cannot read a complete reply, Source discards the result. For JSON it converts Git's NUL-separated porcelain records instead.

To compare both views after an edit, run `git status --porcelain=v1 -uall` and `src status --porcelain=v1 -uall` at the same root.
