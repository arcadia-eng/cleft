# Contributing to Cleft

Report reproducible issues and submit changes through [GitHub](https://github.com/arcadia-eng/cleft). For a bug report, include the command and observed result, Cleft and Git versions, OS and filesystem, and relevant `cleft doctor --json` output. Use a minimal public fixture and remove private paths or credentials.

## Commits and pull requests

- Keep each change focused on one behavior, bug fix, or optimization.
- Write an imperative subject line explaining what changed, and explain why in the commit body (the source files hold zero C comments; rationale lives in git history).
- Include a regression test for every behavior fix and confirm it fails before the fix and passes after.
- For performance changes, include the exact workload, filesystem, hardware, and raw before/after measurements using the [benchmark protocol](bench/README.md).
- Update [`docs/cleft-docs.md`](docs/cleft-docs.md), [`man/cleft.1`](man/cleft.1), and shell completions whenever CLI behavior changes.

## Build and test

Use macOS or Linux, a C17 compiler, `make`, Bash, Python 3, and Git 2.48 or later.

```sh
make
make size
make test
make asan && ./tests/test_unit && bash tests/test_parity.sh ./cleft
python3 tests/check_hygiene.py
```

Run worktree parity changes on a reflink-capable APFS, XFS, or Btrfs volume as well as on a filesystem that falls back to Git. Keep Git wrappers off PATH for the baseline.

## How changes land

- **External contributors:** Open a pull request against `main`. Maintainers review and squash-merge after all six CI checks (`hygiene`, `macos`, `linux (gcc)`, `linux (clang)`, `linux-reflink (xfs)`, `linux-reflink (btrfs)`) pass.
- **Arcadia maintainers:** Work in an isolated lane (`arcadia-lane new <name>`) and land with `qa land .`, which evaluates the merge against [`qa.tasks`](qa.tasks) and records a tree-keyed landing stamp. Any landing can be reverted in one step with `qa undo`. Never commit directly to `main` or force-push.

The project is licensed under the [MIT License](LICENSE).
