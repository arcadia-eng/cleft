# Contributing to Source

Report reproducible issues and submit pull requests through [GitHub](https://github.com/arcadia-eng/source). Include the command and observed output, Source and Git versions, OS and filesystem, and relevant `src doctor --json` output using a minimal public fixture with no private paths or credentials.

## Scope and verification

- Keep each change focused on one behavior, bug fix, or optimization.
- Test worktree parity changes on both a reflink-capable volume (APFS, XFS with `reflink=1`, or Btrfs) and a fallback filesystem (such as ext4). Keep Git wrappers off `PATH` for baselines.
- Use Git 2.48+ (or set `SOURCE_STRICT_GIT=1`) to exercise optional `--relative-paths` and reftable parity tests without skips.

## Landing changes

Open a pull request against `main`. Run `make test` and include the operating system, filesystem and commands you used. Maintainers review the change and check the GitHub Actions results before merging.
