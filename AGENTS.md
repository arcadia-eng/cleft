# cleft agent instructions

Read `~/projects/arcadia/CULTURE.md` (in `arcadia-eng/arcadia`) first and follow it whenever these instructions are silent.

C23 copy-on-write replacement for `git worktree` on macOS APFS and Linux XFS/Btrfs; delegates unsupported filesystems to `git worktree add`. Windows is not supported.

## Guardrails

- NEVER introduce backwards compatibility, legacy layers, legacy shims, or legacy compatibility tests unless specifically authorized by the user. Otherwise it is considered bloat and model misalignment and MUST be deleted. This applies to every repository and every application, critical or not, with no exceptions.
- Keep each change focused on one behavior, bug fix, or optimization.
- Work on an isolated branch. Submit changes through the project review process. Never push directly to `main` or force-push.
- Never delete a worktree directory by hand; use `cleft remove` or `git worktree remove`, and branch detached commits before removal.
- On macOS APFS, do not run `cleft dedupe --apply` while editors hold open writes to those worktrees.
- Review `.cleftinclude` / `.worktreeinclude` in unfamiliar repositories before running `add` or `include`; do not rely on include files when `add` delegates to plain Git.
- Do not mix two `WorktreeCreate` / `WorktreeRemove` hook handlers, and add `.cleft-worktrees/` to `.gitignore` or Git exclude when using `contrib/worktree-hooks/`.

## Verification and benchmarks

- Run parity checks on both a reflink-capable volume (APFS, XFS with `reflink=1`, or Btrfs) and a fallback volume (e.g. ext4).
- Keep `contrib/git-wrapper` and any other Git wrappers off `PATH` when testing or measuring Git baselines.
- Benchmark only on a quiet, dedicated APFS/XFS/Btrfs volume (keep sibling APFS container volumes quiet); never use ext4 results as reflink evidence.
