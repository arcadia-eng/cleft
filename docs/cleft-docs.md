# Cleft documentation

Cleft creates linked Git worktrees with copy-on-write cloning on macOS APFS and Linux XFS or Btrfs. It is built for workflows that spin up many isolated checkouts in parallel, such as running multiple coding agents on one repository or juggling branches in a large monorepo, without paying full checkout time or multiplying disk usage.

Git remains on PATH for delegated operations. The default stripped C17 binary is under 150 KiB with no third-party library dependencies.

## Installation

- **Homebrew:** `brew tap arcadia-eng/cleft https://github.com/arcadia-eng/cleft && brew install cleft`. If tap trust is required, run `brew trust --formula arcadia-eng/cleft/cleft` before retrying the install.
- **Nix with flakes enabled:** `nix profile install github:arcadia-eng/cleft`.
- **Source:** Clone `https://github.com/arcadia-eng/cleft.git`. From the clone, run `make && sudo make install` with a C17 compiler and make. Use `make install PREFIX="$HOME/.local"` for a user-local install.
- **Release archives:** Download the tarball for your OS and CPU and `SHA256SUMS` from [GitHub Releases](https://github.com/arcadia-eng/cleft/releases). Verify the matching checksum before unpacking. For example, on x86_64 Linux:

  ```sh
  archive=cleft-0.1.0-linux-x86_64.tar.gz
  awk -v file="$archive" '$2 == file' SHA256SUMS | sha256sum -c - &&
    tar -xzf "$archive" &&
    mkdir -p "$HOME/.local/bin" &&
    install -m 0755 cleft "$HOME/.local/bin/cleft" &&
    ln -sf cleft "$HOME/.local/bin/git-cleft"
  ```

  Substitute the actual filename and use `shasum -a 256 -c -` if `sha256sum` is unavailable.

If you install into a user directory, put its `bin` directory on PATH. Run `cleft --version` and `git cleft --version` to check both entry points.

## CLI reference

```text
cleft [-C <path>] add [<options>] <path> [<commit-ish>]
cleft [-C <path>] include [--json] <worktree-path>
cleft [-C <path>] doctor [--json]
cleft [-C <path>] <list|lock|unlock|move|remove|repair|prune> [<args>]
```

`-C <path>` or `-C<path>` changes the starting directory. Put it before the subcommand. Repeat it to resolve each subsequent relative directory from the preceding one. With `git cleft`, you can also use Git's `git -C <path> cleft ...` syntax.

### add

```sh
cleft add -b feature/parser ../wt-parser HEAD
cleft add -qd ../wt-test HEAD~1
cleft add --require-cow --verify=hash --detach ../wt-verified HEAD
```

Use `-b <branch>` for a new branch, `-B <branch>` to create or reset one, and `-d` or `--detach` for a detached checkout. Combine compatible short options, for example `-qd` or `-qb <branch>`. Use `--` to end options. Other Git options are supported directly or delegated to Git as needed.

| Option | Effect |
| --- | --- |
| `--require-cow` | Fail instead of falling back to plain `git worktree add` when CoW cannot be used. This does not require every file to originate from a reflink. |
| `--verify=stat` | Default. Use index stat metadata and a timestamp guard to verify donor files. |
| `--verify=hash` | Read and hash donor file contents for verification. |
| `--include` / `--no-include` | Override whether include manifests apply. |
| `--index-version=2\|3\|4` | Override the index version on the native path. |
| `--json` | Report the result as JSON. Check the exit status and, when provided, the `backend` and `fallback_reason` fields. |

### include, doctor and passthrough commands

- `cleft include <worktree-path>` applies an include manifest from the current source worktree to an existing one. Add `--json` for a machine-readable result.
- `cleft doctor --json` reports local filesystem capabilities and relevant repository settings. Omit `--json` for readable text.
- `cleft list`, `lock`, `unlock`, `move`, `remove`, `repair` and `prune` run the corresponding `git worktree` command with the supplied arguments.

## Filesystem requirements

Put source and destination on the same writable reflink-capable volume. On macOS, use APFS. On Linux, use Btrfs or XFS formatted with `reflink=1`. Worktrees on non-CoW filesystems or across volumes can still be created by Git. Native Windows builds are not supported.

Reflinks share file data until a write. Changing a file in the new worktree does not change the source file. Git metadata is still shared, as it is with any linked worktree.

## .worktreeinclude and .cleftinclude

A manifest in the source worktree root lists local files or directories to bring into new worktrees, such as dependency caches. Use one pattern per line:

```gitignore
/node_modules/
/.cache/**/*.bin
!/.cache/private/
```

Patterns match relative to the source root and support recursive globs (`**`) and negations (`!`). Lines starting with `#` are comments. `.cleftinclude` takes precedence over `.worktreeinclude` when both are present. Only matching Git-ignored paths are eligible. Tracked files and `.git` metadata are not copied by the manifest, and paths that would escape through traversal or symlinks are rejected.

Manifest application is enabled by default. Review manifests from unfamiliar repositories, and do not list credentials or other sensitive files. When cleft delegates the whole operation to plain Git, do not rely on include files being copied.

## Configuration

- `git config cleft.autoInclude false` disables automatic manifest application for this repository. Use `--global` to set a user-wide default. `--include` and `--no-include` take precedence for one invocation.
- `git config index.version 2` selects an older index format if another tool needs it. cleft uses v4 unless configured otherwise or overridden with `--index-version`.
- cleft reads relevant Git settings, including the repository object format, sparse checkout and worktree configuration. Depending on the settings, it may ask Git to register the worktree or check out affected paths.

## Coding agent setup

Tell agents to use `cleft add` in the repository's `AGENTS.md`. Keep `git worktree remove` or `cleft remove` for teardown rather than deleting the directory by hand.

- [Worktree lifecycle hooks](https://github.com/arcadia-eng/cleft/tree/main/contrib/worktree-hooks) map `WorktreeCreate` and `WorktreeRemove` JSON command hooks to cleft and Git.
- [Optional Git PATH wrapper](https://github.com/arcadia-eng/cleft/tree/main/contrib/git-wrapper) redirects direct `git worktree add` calls. Use the wrapper only in environments that need transparent interception.

## Troubleshooting

| Symptom | What to check |
| --- | --- |
| `git cleft` is not found | Put the install directory on PATH and check that it contains the `git-cleft` entry point as well as `cleft`. |
| `add` is slower than expected | Read `cleft doctor --json` for `cow_supported` and `detail`, and inspect `backend` or `fallback_reason` from `cleft add --json`. |
| `doctor` reports CoW but `add` delegates | Doctor probes the source volume, not the requested destination. Confirm both paths are on the same volume and check for partial clones or unsupported modes. |
| Ignored files did not appear | Check `cleft.autoInclude`, the active manifest, Git ignore rules and the selected backend. |
| Git refuses to remove a worktree | Check `git worktree list` and inspect the target for changes. Preserve any needed files before removing it. |

Include the cleft and Git versions and relevant doctor output in a bug report. Remove any private paths before sharing it.

## Architecture

1. Read the target tree and indexes from eligible donor worktrees. Reuse blobs only when donor files match the expected Git blob and mode.
2. On the stat path, require both change and modification timestamps to predate the donor index timestamp and check file metadata before and after cloning. The hash path verifies file contents instead.
3. Reflink eligible files with APFS `clonefileat` or Linux `FICLONE`. Materialize files without suitable donors from Git objects. Hand checkout filters and conversions to Git for the affected paths.
4. Reserve a unique worktree admin directory and write its registration files atomically on the native registration path. This avoids Git's concurrent `commondir` race there. Write the binary index with a `TREE` cache-tree, normally in v4 format.

Promisor clones and other unsupported cases delegate to Git instead of assuming that all objects are available locally.

## Benchmarks

On `vercel/next.js` (`f9e8eefcd32d`, 35,856 tracked files, Apple M5, macOS 27.3 APFS, Apple Git 2.54.0, 10 interleaved runs):

| Revision / Scenario | `cleft` | `cleft --verify=hash` | `git-cow` | `git-coworktree` | `git` | `git-twig` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `HEAD` wall median (s) | 0.854 | 1.120 | 2.348 | 2.968 | 4.452 | 8.429 |
| `HEAD` Add+Status median (s) | 1.618 | 1.669 | 2.860 | 3.812 | 5.184 | 8.985 |
| `HEAD` isolated disk delta (MiB) | 16.88 | 16.92 | 18.71 | 18.74 | 299.50 | 17.96 |
| `HEAD~200` wall median (s) | 0.878 | 1.191 | 2.380 | 2.866 | 3.456 | 8.178 |
| `HEAD~200` Add+Status median (s) | 1.640 | 1.901 | 2.998 | 3.576 | 4.165 | 8.697 |
| `HEAD~200` isolated disk delta (MiB) | 65.95 | 65.98 | 68.98 | 68.93 | 295.42 | 68.47 |
| 8-worker swarm at `HEAD` (s, 3 rounds) | 5.685 | 7.272 | 10.338 | 17.509 | 16.611 | 28.943 |
| Git index size at `HEAD` (MiB) | 3.37 | 3.37 | 5.24 | 5.24 | 5.24 | 4.63 |

See [`bench/README.md`](../bench/README.md) for the full methodology, IQR/p95 distributions, Mann-Whitney U p-values, pinned competitor commits, and reproduction command.
