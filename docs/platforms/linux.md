# Arcadia Source on Linux

Use XFS with `reflink=1` or Btrfs for copy-on-write worktrees. Keep the donor and destination on the same mounted filesystem. On ext4, expect Source to run `git worktree add`.

## Check a mount

Run these commands at the repository root. This example places the new worktree in the parent directory.

```sh
unset SOURCE_ALLOW_COPY_FALLBACK
findmnt -T . -o TARGET,FSTYPE
findmnt -T .. -o TARGET,FSTYPE
src doctor --json
```

On XFS, check `xfs_info` for `reflink=1`. The filesystem type alone does not tell you whether the volume supports reflinks. Use `doctor` to check what the kernel accepts on this mount.

In `src/cow_linux.c`, `probe_linux` compares device IDs before it creates two temporary files. It writes 16 KiB to the source. It then calls `ioctl` on the destination descriptor with `FICLONE` and the source descriptor.

| Result | Meaning |
| --- | --- |
| `cow_supported` is true | The kernel accepted the whole-file clone. |
| `extent_shared_verified` is true | The diagnostic probe found `FIEMAP_EXTENT_SHARED` in the destination extent map. |
| `detail` starts with `FICLONE unsupported` | The mount or file pair rejected the clone. Check the filesystem and mount boundaries. |
| `detail` reports a file creation error | Check write access and disk space before you change filesystems. |

`doctor` requests a synchronized extent map with `FS_IOC_FIEMAP`. The probe for `add` skips that extra check. A successful clone does not require the kernel to report shared extents to the diagnostic probe.

## Verify a checkout

Choose a fresh path. Run the following commands on a reflink volume:

```sh
src add --json --require-cow --no-include -d ../linux-check HEAD
git -C ../linux-check status --porcelain
```

Look for `backend` set to `source`. Pick a large, unchanged regular file in the source checkout. Set `file` to its relative path. Compare the bytes and inspect the destination extents:

```sh
cmp "$file" "../linux-check/$file"
filefrag -sv "../linux-check/$file"
```

`cmp` checks content. A `shared` flag in `filefrag` output checks block sharing. Equal bytes alone do not prove a reflink. Remove the test worktree with `src remove ../linux-check`.

On ext4, omit `--require-cow` to allow Git to create the worktree. Check `fallback_reason` in the JSON result. With `--require-cow`, Source refuses delegation and exits with status 128. Do not set `SOURCE_ALLOW_COPY_FALLBACK=1` to test reflinks. It permits ordinary copies.

## How Source reuses a file

Source opens the donor without following the final symlink. It checks the donor's stat data against the index entry. It creates a new destination file with `O_EXCL` before it calls `FICLONE`.

After the clone, Source checks the donor again for concurrent changes. With `--verify=hash` or a plan that requires verification, it hashes the destination as a Git blob. Source records the destination metadata for its new index.

An empty blob needs no data clone. If an individual clone returns `EOPNOTSUPP` or `EINVAL`, Source can copy files up to 16 KiB. That path can increment `cloned_files` too. Use the extent check above when you need proof for one file.

For existing files, `src dedupe --apply` uses `FIDEDUPERANGE` instead. Source groups candidates by device, size and blob ID. It checks byte equality before it asks the kernel to share matching ranges.

## Monitor worktree directories with inotify

`src/monitor_linux.c` opens a nonblocking inotify descriptor. `watch_dir` walks the directory tree and skips `.git`. It requests directory watches with `IN_ONLYDIR` and `IN_DONT_FOLLOW`. A table maps each watch descriptor to its directory path.

`monitor_flush` reads events in 64 KiB batches until the descriptor returns `EAGAIN`. It registers new directories and directories that move into the tree. The status daemon uses the directory and file name to identify the changed path.

Queue overflow, a lost watch, an unmount or a move of a watched directory can invalidate the result. If the monitor cannot reconcile the changes, Source asks Git for the result.

For many active worktrees, check the per-user inotify limits before you start more monitors:

```sh
cat /proc/sys/fs/inotify/max_user_instances
cat /proc/sys/fs/inotify/max_user_watches
```

Each active monitor needs an instance. A worktree with many directories needs many watches, even when few files change. Limit the worktrees you poll if the account approaches either limit.

## Build with GCC or Clang

The Makefile probes `-std=c23` and uses `-std=c2x` when the compiler needs that spelling. It treats warnings as errors. Use a clean build directory for each compiler so that the linker sees matching object files.

```sh
make CC=gcc
make CC=gcc size
make CC=gcc test
```

Use `CC=clang` on all three commands for Clang. Release builds pass `-flto` during compilation and linking. The compiler puts functions and data in separate sections. The linker drops unused sections with `--gc-sections` and sets the maximum page size to 4,096 bytes.

The build runs `strip --strip-all -R .comment` on both executables. `make size` rejects either file at 153,600 bytes or more.

At `arcadia-eng/source` revision `8a7a9e8f57db`, the stripped Linux `src` measured 145,304 B. Both compiler jobs confirmed that `src-sync` measured less than 153,600 B. [CI run 50183663126](https://github.com/arcadia-eng/source/actions/runs/50183663126) passed all six jobs.

## What the reflink jobs check

The Linux compiler jobs run release and sanitizer tests with GCC and Clang. The separate `linux-reflink` jobs in `.github/workflows/ci.yml` test two filesystems:

| Job | Volume | Required evidence |
| --- | --- | --- |
| XFS | 256 MiB loop image with `reflink=1` | `doctor` reports `xfs` and verifies shared extents. |
| Btrfs | 256 MiB loop image with `mkfs.btrfs` | `doctor` reports `btrfs` and verifies shared extents. |

Each job clears the copy override and commits a 256 KiB random file. It creates a detached worktree and requires `backend` to equal `source` and `cloned_files` to equal one. It compares both files and checks `filefrag -sv` for `shared`. It then runs the parity tests with `TMPDIR` on that mount.
