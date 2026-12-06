# Git PATH wrapper

Thin `git` shim ([git](git)) that intercepts `git worktree add` and execs `cleft add`, passing every other Git command straight to the next `git` executable on `PATH`.

## Setup

Install `git` into a directory ahead of system Git on `PATH` (for example `~/.local/lib/cleft-git-wrapper/git`) with `chmod +x`.

## Guardrails

- Keep this wrapper directory off `PATH` when running parity baselines or [benchmarks](../../bench/README.md).
- Set `CLEFT_GIT_WRAPPER_ACTIVE=1` to bypass interception for a single command.
