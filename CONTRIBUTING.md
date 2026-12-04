# Contributing to cleft

Report reproducible issues and submit changes through
[GitHub](https://github.com/arcadia-eng/cleft). For a bug report, include
the command and observed result, cleft and Git versions, OS and
filesystem, and relevant `cleft doctor --json` output. Use a minimal
public fixture and remove private paths or credentials.

## Build and test

Use macOS or Linux, a C17 compiler, make, Bash, Python 3 and Git 2.48 or later.

```sh
make
make test
make size
python3 tests/check_hygiene.py
```

Run worktree parity changes on a reflink-capable APFS, XFS or Btrfs volume
as well as on a filesystem that falls back to Git. Keep Git wrappers off
PATH for the baseline. For performance changes, include the workload,
filesystem and raw measurements. Follow the [benchmark protocol](bench/README.md).

Keep patches focused. Include a regression test for behavior changes and
update the [command reference](docs/cleft-docs.md) if the interface changes.
The project is licensed under the [MIT License](LICENSE).
