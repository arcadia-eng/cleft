# Cleft documentation

See the [installation instructions](../README.md), [benchmarks](../bench/README.md) and [manual](../man/cleft.1) for command options and JSON fields.

## Create a worktree

Run `cleft add -b topic ../topic HEAD` to start a branch or `cleft add -d ../review HEAD` for a detached checkout. Use `cleft -C <repo> add` from another directory.

Use `--require-cow` to refuse a fallback to Git. Use `--verify=hash` to check donor contents against Git object IDs instead of relying on index metadata and timestamps.

## Reclaim space

Run `cleft dedupe --json` to see how many bytes identical, clean tracked files can share. Use `cleft dedupe --apply` to share them. On APFS, close editors that can write to the files first.

Preview cleanup with `cleft gc --dry-run --older-than 7d`. Omit `--dry-run` to remove eligible linked worktrees. The default age is 24 hours since the latest change outside `.git`.

Cleft skips the main and current worktrees, missing directories, locked or active checkouts, and worktrees that contain another registered checkout or lack a recoverable commit. Even `--older-than 0 --attic` respects these checks.

Cleft keeps dirty or unmerged worktrees unless you pass `--attic`. That option creates and verifies a snapshot before removal. **Snapshots exclude Git-ignored files.** Save any ignored files you need before cleanup.

## Recover a worktree

1. Run `cleft attic list` to find the snapshot ID.
2. Run `cleft attic restore <id> ../recovered`. Cleft verifies the snapshot and restores commits, staged and unstaged changes, untracked files and symlinks.
3. Check the restored worktree. Restore keeps the snapshot. Use `cleft attic drop <id>` to delete it permanently.

Use `cleft prune --dry-run` to preview stale registrations. In addition to Git's prune rules, Cleft removes registrations for missing directories with an `initializing` lock older than one hour by default.

## Filesystem requirements

Source and destination must be on the same writable reflink-capable volume: APFS on macOS, or Btrfs / XFS (`reflink=1`) on Linux. Unsupported filesystems and cross-volume destinations fall back to `git worktree add`. Windows is not supported. Linked worktrees share Git metadata as in standard Git.

## Include manifests and Git config

- Place `.cleftinclude` (takes precedence) or `.worktreeinclude` at the source worktree root to copy matching Git-ignored paths into new worktrees.
- Manifest application is enabled by default. Review manifests from unfamiliar repositories, never list credentials, and do not rely on include files when `add` delegates to plain Git.
- Run `cleft include -- <path>` to apply the source manifest to an existing worktree.
- `git config cleft.autoInclude false` disables automatic includes; `--include` / `--no-include` overrides it for one command.
- `git config index.version 2` selects Index v2 when another tool requires it.

## Worktree teardown and troubleshooting

Always remove worktrees with `cleft remove`, `cleft gc`, or `git worktree remove` instead of deleting directories by hand, and branch detached commits before manual removal. For agent hooks and Git wrappers, see [contrib/worktree-hooks](../contrib/worktree-hooks/README.md) and [contrib/git-wrapper](../contrib/git-wrapper/README.md).

| Symptom | Check |
| --- | --- |
| `add` is slower than expected | Inspect `cleft doctor --json` and `backend` / `fallback_reason` from `cleft add --json`. |
| `doctor` reports CoW but `add` delegates | Doctor probes the source volume, not the requested destination. Confirm both paths are on the same volume and check for partial clones or unsupported config modes. |
