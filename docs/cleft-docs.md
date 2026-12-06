# Cleft documentation

Reference for Cleft CLI commands, filesystem behavior, include manifests, and Git configuration. For installation and benchmarks, see [README.md](../README.md) and [bench/README.md](../bench/README.md).

## CLI reference

```text
cleft [-C <path>] add [<options>] <path> [<commit-ish>]
cleft [-C <path>] dedupe [--apply] [--json] [-q|--quiet]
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

### include, doctor, and passthrough commands

- `cleft include [--json] <worktree-path>` applies the source worktree's include manifest to an existing worktree. Pass `--` before paths starting with `-`.
- `cleft doctor [--json]` probes the source volume's CoW capability and repository settings.
- `list`, `lock`, `unlock`, `move`, `remove`, `repair`, and `prune` pass through to `git worktree`.

## Filesystem requirements

Source and destination must be on the same writable reflink-capable volume: APFS on macOS, or Btrfs / XFS (`reflink=1`) on Linux. Unsupported filesystems and cross-volume destinations fall back to `git worktree add`. Windows is not supported. Linked worktrees share Git metadata as in standard Git.

## Include manifests and Git config

- Place `.cleftinclude` (takes precedence) or `.worktreeinclude` at the source worktree root to copy matching Git-ignored paths into new worktrees.
- Manifest application is enabled by default. Review manifests from unfamiliar repositories, never list credentials, and do not rely on include files when `add` delegates to plain Git.
- `git config cleft.autoInclude false` disables automatic includes; `--include` / `--no-include` overrides it for one command.
- `git config index.version 2` selects Index v2 when another tool requires it.

## Worktree teardown and troubleshooting

Always remove worktrees with `cleft remove` or `git worktree remove` instead of deleting directories by hand, and branch detached commits before removal. For agent hooks and Git wrappers, see [contrib/worktree-hooks](../contrib/worktree-hooks/README.md) and [contrib/git-wrapper](../contrib/git-wrapper/README.md).

| Symptom | Check |
| --- | --- |
| `add` is slower than expected | Inspect `cleft doctor --json` and `backend` / `fallback_reason` from `cleft add --json`. |
| `doctor` reports CoW but `add` delegates | Confirm source and destination share one volume and check for partial clones or unsupported config modes. |
