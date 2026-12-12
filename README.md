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

Cleft creates Git worktrees on macOS and Linux. It works with your existing repositories and needs no background service. On filesystems without copy-on-write support, it uses `git worktree add`.

## Why Cleft

If five coding agents work on five branches, each needs its own files. Git already shares the commit history, but a normal checkout writes a separate copy of each tracked file.

On APFS, XFS with reflinks, and Btrfs, Cleft can share the disk blocks of unchanged files. Each checkout still has its own index and working directory. When an agent edits a file, the filesystem gives that checkout its own copy of the changed blocks.

## Quick start

To install with Homebrew, add this repository as a tap first:

```sh
brew tap arcadia-eng/cleft https://github.com/arcadia-eng/cleft.git
brew install arcadia-eng/cleft/cleft
```

| Other methods | Command |
| --- | --- |
| Source (C23 compiler + make) | `make && sudo make install` |
| Release binaries | [GitHub Releases](https://github.com/arcadia-eng/cleft/releases/latest) |
| Nix flake | `nix profile install github:arcadia-eng/cleft` |

```sh
cleft doctor --json
cleft add -b feature/parser ../wt-parser
cleft list
cleft dedupe
cleft gc --dry-run
cleft attic list
cleft remove ../wt-parser
```

Run the example in a repository with at least one commit. It creates a worktree beside the repository, previews disk savings and cleanup, then removes the example worktree.

- `cleft dedupe` reports which clean files can share disk blocks. Close editors that can write to those files on APFS before using `--apply`.
- `cleft gc --dry-run` shows which linked worktrees are eligible for cleanup. The default age is 24 hours.
- `cleft gc --attic` saves eligible worktrees with local changes or unmerged commits before removal. It does not save ignored files. Restore a snapshot with `cleft attic restore <id>`.

See the [CLI reference](docs/cleft-docs.md) for all flags, include rules and JSON output.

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

Give each agent its own branch and worktree. Use `cleft add --no-include` to start without ignored files. For automatic setup, use the [worktree hook scripts](contrib/worktree-hooks/README.md) or the [Git PATH wrapper](contrib/git-wrapper/README.md).

## Development

Cleft uses C23 and system libraries. Run `make`, `make size` and `make test` from the repository root. See [Contributing](CONTRIBUTING.md) to submit a pull request.

[Changelog](CHANGELOG.md) | [Security](SECURITY.md) | [MIT license](LICENSE)
