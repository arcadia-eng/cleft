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
    <a href="#coding-agents">Coding agents</a> |
    <a href="#development">Development</a> |
    <a href="https://cleft.arcadia.is">Website</a>
  </p>
</div>

Cleft is a copy-on-write replacement for `git worktree` written in pure C17. On filesystems without reflink support, Cleft delegates to `git worktree add`. Windows is not supported.

## Why Cleft

Running five to twenty coding agents on one repository, or juggling parallel branches in a large monorepo, turns worktree creation into a hot path. Plain `git worktree add` inflates and writes every tracked file from scratch, stalling startup and multiplying disk usage by the number of active checkouts.

On macOS APFS (`clonefileat`) and Linux XFS or Btrfs (`FICLONE`), clean tracked files share physical extents until edited. Cleft reads the Git object database directly, clones verified donor files without spawning extra Git subprocesses, writes a binary Index v4 with a `TREE` cache-tree, and reserves worktree admin directories atomically to avoid Git's concurrent `commondir` race. Existing worktrees created by plain Git can be deduplicated retroactively with `cleft dedupe --apply`.

## Quick start

| Method | Command |
| --- | --- |
| Homebrew (macOS / Linux) | `brew install arcadia-eng/cleft/cleft` |
| Source (C17 compiler + make) | `make && sudo make install` |
| Release binaries | [GitHub Releases](https://github.com/arcadia-eng/cleft/releases) |
| Nix flake | `nix profile install github:arcadia-eng/cleft` |

```sh
cleft add -b feature/parser ../wt-parser
cleft dedupe                  # dry run across existing worktrees
cleft dedupe --apply          # deduplicate clean tracked files in place
cleft gc --dry-run            # preview stale linked worktree cleanup
cleft attic list              # list snapshots saved by cleft gc --attic
cleft doctor --json           # inspect local CoW support
cleft list && cleft remove ../wt-parser
```

On macOS APFS, avoid running `cleft dedupe --apply` while editors hold open writes to those worktrees. Full CLI flags, `.cleftinclude` rules, and JSON schemas are in [docs/cleft-docs.md](docs/cleft-docs.md) and `man cleft` ([man/cleft.1](man/cleft.1)).

## Benchmarks

Measured on `vercel/next.js` (`f9e8eefcd32d`, 35,856 tracked files) on an Apple M5 (macOS 27.3 arm64, APFS, Apple Git 2.54.0, Cleft 0.1.0) via [`bench/bench.py`](bench/bench.py).

| Tool | Single HEAD (s) | vs Git | Disk (MiB) | 8-worker swarm (s) | Swarm vs Git |
| --- | ---: | ---: | ---: | ---: | ---: |
| `cleft` | 0.854 | 5.21x | 16.88 | 5.685 | 2.92x |
| `cleft --verify=hash` | 1.120 | 3.97x | 16.92 | 7.272 | 2.28x |
| `git-cow` | 2.348 | 1.90x | 18.71 | 10.338 | 1.61x |
| `git-coworktree` | 2.968 | 1.50x | 18.74 | 17.509 | 0.95x |
| `git` | 4.452 | 1.00x | 299.50 | 16.611 | 1.00x |
| `git-twig` | 8.429 | 0.53x | 17.96 | 28.943 | 0.57x |

Full HEAD~200 results, p-values (all `p <= 0.00073` vs `cleft`), methodology, and pinned competitor commits are in [bench/README.md](bench/README.md).

## Coding agents

Example downstream `AGENTS.md` snippet:

```markdown
Create linked worktrees with cleft add -b <branch> <path>.
Use --no-include when a worktree must start without ignored files.
List and remove worktrees with cleft list and cleft remove <path>.
```

For automatic integration, use the [worktree hook scripts](contrib/worktree-hooks/README.md) or the [Git PATH wrapper](contrib/git-wrapper/README.md).

## Development

Build and verify locally with `make && make size && make test`, `make asan`, and `python3 tests/check_hygiene.py`. See [CONTRIBUTING.md](CONTRIBUTING.md), [SECURITY.md](SECURITY.md), and [LICENSE](LICENSE) (MIT).
