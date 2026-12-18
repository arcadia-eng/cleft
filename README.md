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
    <a href="https://stack.arcadia.is/cleft">Website</a>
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

- `cleft add --json` reports the new worktree's final commit in `checkout.head` and its hash algorithm in `checkout.algorithm`. Cleft omits `checkout` if it cannot verify `HEAD`.
- `cleft dedupe` reports which clean files can share disk blocks. Close editors that can write to those files on APFS before using `--apply`.
- `cleft prune --dry-run` previews stale registrations. Cleft also prunes a missing worktree if its lock says exactly `initializing` and is over an hour old. Use `--expire=<time>` to change the cutoff. Use a different lock reason for offline worktrees.
- `cleft gc --dry-run` shows which linked worktrees are eligible for cleanup. The default age is 24 hours.
- `cleft gc --attic` saves eligible worktrees with local changes or unmerged commits before removal. It does not save ignored files. Restore a snapshot with `cleft attic restore <id>`.

See the [usage guide](docs/README.md) for common options, include rules and JSON output.

## Benchmarks

Measured on `facebook/react` (`d1a08db8453d`, 7,312 tracked files) on an Apple M5 (macOS 27.3 arm64, APFS, Apple Git 2.54.0, Cleft 0.2.1) via [`bench/bench.py`](bench/bench.py).

| Tool | Single HEAD (s) | vs Git | Disk (MiB) | 8-worker swarm (s) | Swarm vs Git |
| --- | ---: | ---: | ---: | ---: | ---: |
| `cleft` | 0.182 | 6.05x | 2.92 | 1.730 | 15.58x |
| `git-cow` | 0.358 | 3.08x | 3.46 | 3.100 | 8.70x |
| `cleft --verify=hash` | 0.962 | 1.15x | 2.93 | 7.029 | 3.83x |
| `git-coworktree` | 1.081 | 1.02x | 3.45 | 7.306 | 3.69x |
| `git` | 1.104 | 1.00x | 66.00 | 26.954 | 1.00x |
| `git-twig` | 1.977 | 0.56x | 3.50 | 12.872 | 2.09x |

See [the benchmark guide](bench/README.md) for `HEAD~200`, `Add+Status`, p-values, pinned competitors, and historical `vercel/next.js` (Cleft 0.1.0) results.

## Coding agents

Give each agent its own branch and worktree. Use `cleft add --no-include` to start without ignored files. For automatic setup, use the [worktree hook scripts](contrib/worktree-hooks/README.md) or the [Git PATH wrapper](contrib/git-wrapper/README.md).

## Development

Cleft uses C23 and system libraries. Run `make`, `make size` and `make test` from the repository root. See [Contributing](CONTRIBUTING.md) to submit a pull request.

[Changelog](CHANGELOG.md) | [Security](SECURITY.md) | [MIT license](LICENSE)
