# Cleft documentation

Reference for Cleft CLI commands, filesystem behavior, include manifests, and Git configuration. For installation and benchmarks, see [README.md](../README.md) and [bench/README.md](../bench/README.md).

## CLI reference

```text
cleft [-C <path>] add [<options>] <path> [<commit-ish>]
cleft [-C <path>] dedupe [--apply] [--json] [-q|--quiet]
cleft [-C <path>] gc [--dry-run|-n] [--older-than <dur>] [--attic] [--json]
cleft [-C <path>] attic <list|restore|drop> [<args>] [--json]
cleft [-C <path>] include [--json] <worktree-path>
cleft [-C <path>] doctor [--json]
cleft [-C <path>] <list|lock|unlock|move|remove|repair|prune> [<args>]
```

`-C <path>` or `-C<path>` changes the starting directory before running the subcommand and may be repeated. Pass `-h` or `--help` to print usage and exit `0`.

### add

Use `cleft add` with standard `git worktree add` options plus these Cleft options:

| Option | Effect |
| --- | --- |
| `--require-cow` | Fail instead of falling back to plain `git worktree add` when CoW cannot be used. |
| `--verify=stat` | Default. Verify donor files with index stat metadata and a timestamp guard. |
| `--verify=hash` | Hash donor file contents against Git object IDs before reuse. |
| `--include` / `--no-include` | Override whether `.cleftinclude` / `.worktreeinclude` applies. |
| `--index-version=2\|3\|4` | Override the Git index version written on the native path. |
| `--json` | Emit JSON with `backend` and `fallback_reason` fields. |

### dedupe

`cleft dedupe` scans all linked and main worktrees in the current repository for clean, tracked, byte-identical regular files on the same filesystem that do not yet share copy-on-write extents.

| Option | Effect |
| --- | --- |
| `--apply` | Deduplicate candidate files in place (`FIDEDUPERANGE` on Linux XFS/Btrfs; atomic `clonefileat`, rename, and index stat update on macOS APFS). Without `--apply`, runs in dry-run mode. |
| `--json` | Emit machine-readable counts, `reclaimable_bytes`, `reclaimed_bytes`, `filesystem`, and `cow_supported`. |
| `-q` / `--quiet` | Suppress text output. |

On macOS APFS, avoid running `cleft dedupe --apply` while editors hold open writes to those worktrees. See `man/cleft.1` for the complete JSON schema and skip rules.

### gc

`cleft gc` scans linked worktrees in the current repository and removes stale checkouts. It never modifies the main worktree.

| Option | Effect |
| --- | --- |
| `--dry-run`, `-n` | Classify linked worktrees and report planned actions without removing checkouts or writing snapshots. |
| `--older-than <dur>` | Minimum age since the latest modification across non-`.git` worktree entries. Supports `0`, `<N>s`, `<N>m`, `<N>h`, `<N>d`, and `<N>w`, and accepts `--older-than=<dur>`. Default is `24h` (`86400s`). |
| `--attic` | Snapshot dirty or unmerged stale worktrees into `<common_dir>/cleft-attic/<id>/` and verify SHA-256 digests and bundles before removing them. Without `--attic`, dirty or unmerged worktrees are kept untouched. |
| `--json` | Emit JSON with `scanned`, `removed`, `attic_removed`, `skipped_locked`, `skipped_active`, `kept_dirty`, `reclaimed_bytes`, `worktrees`, and `elapsed_ms`. |

Locked worktrees, the current worktree containing `cwd`, missing directories, active Git lock files, live PID or session lock files, and worktrees newer than `--older-than` are always skipped, even with `--attic` and `--older-than 0`. Cleft keeps worktrees that contain another registered checkout or have no commit to restore. Attic snapshots do not include Git-ignored files. Invalid durations or unknown flags exit `128`. See `man/cleft.1` for the full skip rules, `main_ref` resolution order, snapshot layout, and JSON schema.

### attic

`cleft attic` manages verified snapshots created by `cleft gc --attic` under `<common_dir>/cleft-attic/`.

| Subcommand | Effect |
| --- | --- |
| `cleft attic list [--json]` | List snapshots sorted newest-first. |
| `cleft attic restore [--json] [--] <id> [path]` | Verify snapshot integrity, recreate a CoW worktree at `path`, unbundle unmerged commits, apply staged and unstaged patches, and restore untracked files and symlinks. Restoring keeps the snapshot. |
| `cleft attic drop [--json] <id>` | Permanently delete snapshot `<id>`. |

### include, doctor, and passthrough commands

- `cleft include [--json] <worktree-path>` applies the source worktree's include manifest to an existing worktree. Pass `--` before paths starting with `-`.
- `cleft doctor [--json]` probes the source volume's CoW capability and repository settings.
- `list`, `lock`, `unlock`, `move`, `remove`, and `repair` pass through to `git worktree`.
- `prune` runs Git's prune and also removes registrations with a missing directory and an `initializing` lock older than one hour. All other locks stay in place. Use `--expire=<time>` for a different cutoff, `--dry-run` to preview or `--verbose` to report removals.

## Filesystem requirements

Source and destination must be on the same writable reflink-capable volume: APFS on macOS, or Btrfs / XFS (`reflink=1`) on Linux. Unsupported filesystems and cross-volume destinations fall back to `git worktree add`. Windows is not supported. Linked worktrees share Git metadata as in standard Git.

## Include manifests and Git config

- Place `.cleftinclude` (takes precedence) or `.worktreeinclude` at the source worktree root to copy matching Git-ignored paths into new worktrees.
- Manifest application is enabled by default. Review manifests from unfamiliar repositories, never list credentials, and do not rely on include files when `add` delegates to plain Git.
- `git config cleft.autoInclude false` disables automatic includes; `--include` / `--no-include` overrides it for one command.
- `git config index.version 2` selects Index v2 when another tool requires it.

## Worktree teardown and troubleshooting

Always remove worktrees with `cleft remove`, `cleft gc`, or `git worktree remove` instead of deleting directories by hand, and branch detached commits before manual removal. For agent hooks and Git wrappers, see [contrib/worktree-hooks](../contrib/worktree-hooks/README.md) and [contrib/git-wrapper](../contrib/git-wrapper/README.md).

| Symptom | Check |
| --- | --- |
| `add` is slower than expected | Inspect `cleft doctor --json` and `backend` / `fallback_reason` from `cleft add --json`. |
| `doctor` reports CoW but `add` delegates | Doctor probes the source volume, not the requested destination. Confirm both paths are on the same volume and check for partial clones or unsupported config modes. |
