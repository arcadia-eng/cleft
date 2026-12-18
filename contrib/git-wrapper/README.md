# Git PATH wrapper

The [wrapper](git) runs `src add` for `git worktree add`. It sends all other commands to the next `git` on `PATH`.

## Setup

Install `git` into a directory ahead of system Git on `PATH` (for example `~/.local/lib/source-git-wrapper/git`) with `chmod +x`.

## When to bypass the wrapper

- Keep this wrapper directory off `PATH` when running parity baselines or [benchmarks](../../bench/README.md).
- Set `SOURCE_GIT_WRAPPER_ACTIVE=1` to bypass interception for a single command.
