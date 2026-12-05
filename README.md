<div align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset=".github/brand/arcadia-mark-white.svg">
    <source media="(prefers-color-scheme: light)" srcset=".github/brand/arcadia-mark-black.svg">
    <img alt="Arcadia" src=".github/brand/arcadia-mark-black.svg" width="80">
  </picture>
  <h1>Cleft</h1>
  <p>Create Git worktrees with copy-on-write on macOS and Linux.</p>
  <p>
    <a href="#why-cleft">Why Cleft</a> |
    <a href="#quick-start">Quick start</a> |
    <a href="#benchmarks">Benchmarks</a> |
    <a href="#how-it-works">How it works</a> |
    <a href="#repository-layout">Repository layout</a> |
    <a href="#development">Development</a> |
    <a href="https://cleft.arcadia.is">Website</a>
  </p>
</div>

Cleft is a copy-on-write replacement for `git worktree` written in pure C17. The default stripped binary is under 150 KiB with no third-party library dependencies, and creates ordinary linked Git worktrees on macOS APFS and Linux XFS or Btrfs.

On filesystems without reflink support, Cleft delegates to `git worktree add`. Windows is not supported.

## Why Cleft

Running five to twenty coding agents on one repository, or juggling parallel branches in a large monorepo, turns worktree creation into a hot path. Plain `git worktree add` inflates and writes every tracked file from scratch, stalling task startup and multiplying working-tree disk usage by the number of active checkouts.

Local copy-on-write filesystems already solve byte-for-byte duplication. On macOS APFS (`clonefileat`) and Linux XFS or Btrfs (`FICLONE`), clean tracked files share physical extents until either copy is edited. Ten linked worktrees take a fraction of the time and disk space while remaining standard Git worktrees for editors, build tools, and `git`.

Wrapper tools still shell out to Git subprocesses, clone file by file, and contend on Git's `.git/worktrees` registration path under parallel spawns. Cleft reads packfiles, trees, and indexes directly in-process, clones verified subtrees in one syscall on APFS, writes a prefix-compressed Index v4 with a `TREE` cache-tree, and registers worktrees atomically.

## Quick start

| Install with | Command or instructions |
| --- | --- |
| Homebrew | `brew tap arcadia-eng/cleft https://github.com/arcadia-eng/cleft && brew install cleft` |
| [GitHub Releases](https://github.com/arcadia-eng/cleft/releases) | Download the tarball for your OS and CPU and verify it against `SHA256SUMS`. See [release archive instructions](docs/cleft-docs.md#installation). |
| Nix with flakes enabled | `nix profile install github:arcadia-eng/cleft` |
| Source | Clone this repository, then run `make && sudo make install`. |

From a Git working tree:

```sh
cleft add -b feature/work ../wt-feature
git cleft add --detach ../wt-old HEAD~1
cleft list
cleft remove ../wt-feature
```

## Usage

- `cleft -C <path> add ...` starts from another directory (repeatable).
- `cleft add --require-cow ...` fails instead of falling back to plain Git.
- `--verify=stat` (default) checks donor metadata and timestamps; `--verify=hash` verifies file contents against Git object IDs.
- `.cleftinclude` or `.worktreeinclude` copies listed Git-ignored paths into new worktrees. Opt out with `--no-include` or `git config cleft.autoInclude false`.
- `cleft dedupe` scans all worktrees for clean, tracked, byte-identical regular files on the same filesystem that do not yet share copy-on-write extents. It runs in dry-run mode by default; pass `--apply` to deduplicate in place, `--json` for machine-readable output, or `-q`/`--quiet` to suppress text output.
- `cleft doctor --json` reports local filesystem capabilities. `list`, `lock`, `unlock`, `move`, `remove`, `repair`, and `prune` pass through to Git.

### Deduplicating existing worktrees

Worktrees created with `git worktree add` store separate copies of identical tracked files. Use `cleft [-C <path>] dedupe [--apply] [--json] [-q|--quiet]` to find and deduplicate them across all worktrees in the repository:

```sh
cleft dedupe             # Dry run without modifying files
cleft dedupe --apply     # Deduplicate candidate files in place
cleft dedupe --json      # Emit machine-readable counts and byte totals
```

- Dry-run mode runs by default and prints candidate files and reclaimable bytes without modifying files.
- `--apply` deduplicates clean, tracked, byte-identical regular files on the same filesystem in place, using `FIDEDUPERANGE` on Linux XFS or Btrfs and atomic `clonefileat`, rename, and Git index stat updates on macOS APFS.
- `cleft dedupe` groups tracked files matching their index entry by device, size, and Git blob OID, verifies byte equality, and skips symlinks, symlinked parent directories, hardlinks, zero-byte and unallocated sparse files, dirty or modified files, cross-device paths, macOS files with explicit ACLs, BSD flags, or custom xattrs, and already-shared extents. On macOS APFS, avoid running `--apply` while editors hold open writes to those worktrees.
- `--json` outputs `ok`, `dry_run`, `worktrees_scanned`, `files_scanned`, `candidate_files`, `deduped_files`, `skipped_already_shared`, `skipped_dirty`, `skipped_other`, `reclaimable_bytes`, `reclaimed_bytes`, `filesystem`, `cow_supported`, and `elapsed_ms`. `reclaimable_bytes` and `reclaimed_bytes` count deduplicated logical extent bytes; actual freed disk blocks can be smaller under transparent filesystem compression or when external reflinks or snapshots hold references.
- `-q` or `--quiet` suppresses text output.

### Coding agents

Example `AGENTS.md` instructions:

```markdown
Create linked worktrees with cleft add -b <branch> <path>.
Use --no-include when a worktree must start without ignored files.
List and remove worktrees with cleft list and cleft remove <path>.
```

Use the [worktree hook scripts](contrib/worktree-hooks/README.md) for coding agents that support worktree lifecycle hooks, or the [Git PATH wrapper](contrib/git-wrapper/README.md) for tools that invoke `git worktree add` directly.

## Benchmarks

Measured on `vercel/next.js` (`f9e8eefcd32d`, 35,856 tracked files) on an Apple M5 (10 CPUs, 16 GiB RAM, macOS 27.3 arm64, APFS) with Apple Git 2.54.0 and Cleft 0.1.0 (142,792 bytes stripped). Single-worktree timings use one warmup plus 10 interleaved round-robin runs (`seed=0`) via [`bench/bench.py`](bench/bench.py). Physical disk deltas use 3 runs on a dedicated Spotlight-disabled APFS sparse volume so background OS writes do not skew `statvfs`.

### Single worktree at HEAD (35,856 files)

| Tool | Wall median (s) | IQR (s) | p95 (s) | vs Git | Status (ms) | Add+Status (s) | Index (MiB) | Disk (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `cleft` | 0.854 | 0.181 | 1.105 | 5.21x | 754.2 | 1.618 | 3.37 | 16.88 |
| `cleft --verify=hash` | 1.120 | 0.123 | 1.420 | 3.97x | 553.5 | 1.669 | 3.37 | 16.92 |
| `git-cow` | 2.348 | 0.582 | 3.227 | 1.90x | 493.8 | 2.860 | 5.24 | 18.71 |
| `git-coworktree` | 2.968 | 0.677 | 3.941 | 1.50x | 817.2 | 3.812 | 5.24 | 18.74 |
| `git` | 4.452 | 1.457 | 6.232 | 1.00x | 777.2 | 5.184 | 5.24 | 299.50 |
| `git-twig` | 8.429 | 1.425 | 10.328 | 0.53x | 612.3 | 8.985 | 4.63 | 17.96 |

### Single worktree at HEAD~200 (1,679 changed paths)

| Tool | Wall median (s) | IQR (s) | p95 (s) | vs Git | Status (ms) | Add+Status (s) | Index (MiB) | Disk (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `cleft` | 0.878 | 0.107 | 0.942 | 3.94x | 770.9 | 1.640 | 3.31 | 65.95 |
| `cleft --verify=hash` | 1.191 | 0.231 | 1.599 | 2.90x | 714.0 | 1.901 | 3.31 | 65.98 |
| `git-cow` | 2.380 | 0.201 | 2.778 | 1.45x | 568.7 | 2.998 | 5.14 | 68.98 |
| `git-coworktree` | 2.866 | 0.625 | 3.664 | 1.21x | 758.3 | 3.576 | 5.14 | 68.93 |
| `git` | 3.456 | 0.716 | 4.529 | 1.00x | 706.7 | 4.165 | 5.14 | 295.42 |
| `git-twig` | 8.178 | 1.911 | 10.312 | 0.42x | 534.1 | 8.697 | 4.54 | 68.47 |

### Concurrent 8-worker swarm at HEAD (3 rounds x 8 workers)

| Tool | Batch median (s) | All 3 batches (s) | vs Git | Workers passed |
| --- | ---: | --- | ---: | ---: |
| `cleft` | 5.685 | 5.635, 5.685, 5.759 | 2.92x | 24/24 |
| `cleft --verify=hash` | 7.272 | 7.184, 7.272, 7.376 | 2.28x | 24/24 |
| `git-cow` | 10.338 | 9.538, 10.338, 11.427 | 1.61x | 24/24 |
| `git` | 16.611 | 16.042, 16.611, 20.128 | 1.00x | 24/24 |
| `git-coworktree` | 17.509 | 15.835, 17.509, 19.560 | 0.95x | 24/24 |
| `git-twig` | 28.943 | 24.687, 28.943, 31.230 | 0.57x | 24/24 |

Both `cleft` and `cleft --verify=hash` are shown because `git-twig` hashes cloned files by default while `git-cow` and `git-coworktree` verify metadata. `git-cow add` runs `git status` and `git clean -ffd` before returning, which warms directory caches for the following `git status` at the cost of roughly 0.5 s inside `add`. Full methodology, p-values (all `p <= 0.00073` vs `cleft`), and pinned competitor commits are in the [benchmark protocol](bench/README.md).

## How it works

- The stat verifier matches donor files against the Git index, requiring modification and change timestamps older than the index timestamp and checking metadata before and after cloning. `--verify=hash` hashes cloned file contents against expected Git object IDs and recovers mismatches from the object database.
- On macOS APFS, Cleft clones verified directory subtrees with `clonefileat`, strips extra entries, and materializes only differing files from Git objects. On Linux XFS and Btrfs, it reflinks files with `FICLONE`.
- `cleft dedupe --apply` deduplicates clean tracked files across existing worktrees on the same filesystem with `FIDEDUPERANGE` on Linux XFS or Btrfs and atomic `clonefileat`, rename, and Git index stat updates on macOS APFS.
- Cleft writes a binary Index v4 with a `TREE` cache-tree by default and reserves a unique worktree admin directory atomically to avoid Git's concurrent `commondir` race.
- Git handles promisor partial clones, filesystems without reflinks, and individual files requiring clean/smudge filters.

## Repository layout

| Path | Contents |
| --- | --- |
| [`src/`](src/) | C17 CLI, Git object and index formats, and filesystem backends |
| [`tests/`](tests/) | Unit tests, Git worktree parity suite, and hygiene checker |
| [`bench/`](bench/) | Multi-tool benchmark runner, methodology, and results |
| [`docs/`](docs/) | Installation, CLI reference, and architecture guide |
| [`contrib/`](contrib/) | Optional worktree lifecycle hook scripts and Git PATH wrapper |

## Development

```sh
make                             # Build the CLI
make test                        # Run unit and parity tests
make size                        # Check the stripped binary size
python3 tests/check_hygiene.py   # Check tracked files
```

## How a change lands

Maintainers land small, single-purpose commits from isolated lanes through `qa land`, verified by the task graph in [`qa.tasks`](qa.tasks) and reversible with `qa undo`. External contributors open focused GitHub pull requests, squash-merged after all six CI jobs pass across macOS APFS, Linux GCC/Clang, and Linux XFS/Btrfs reflink tests. See [Contributing](CONTRIBUTING.md) and the [Code of Conduct](CODE_OF_CONDUCT.md).

## Documentation

Read the [installation and CLI reference](docs/cleft-docs.md), the [benchmark protocol](bench/README.md), or the [changelog](CHANGELOG.md).

## Security

Report vulnerabilities privately through the repository's [Security tab](https://github.com/arcadia-eng/cleft/security). See [SECURITY.md](SECURITY.md).

## License

[MIT](LICENSE).
