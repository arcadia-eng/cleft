# Contributing to Cleft

Report reproducible issues and submit pull requests through [GitHub](https://github.com/arcadia-eng/cleft). Include the command and observed output, Cleft and Git versions, OS and filesystem, and relevant `cleft doctor --json` output using a minimal public fixture with no private paths or credentials.

## Scope and verification

- Keep each change focused on one behavior, bug fix, or optimization.
- Test worktree parity changes on both a reflink-capable volume (APFS, XFS with `reflink=1`, or Btrfs) and a fallback filesystem (such as ext4). Keep Git wrappers off `PATH` for baselines.
- Use Git 2.48+ (or set `CLEFT_STRICT_GIT=1`) to exercise optional `--relative-paths` and reftable parity tests without skips.

## Landing changes

- **External contributors:** Open a pull request against `main`. Maintainers squash-merge after CI checks pass.
- **Arcadia maintainers:** Work in an isolated lane (`arcadia-lane new <name>`) and land with `qa land .` (revert with `qa undo`). Never push directly to `main` or force-push.
